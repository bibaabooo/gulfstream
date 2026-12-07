// d3d12_xs: command allocators and command lists.
//
// A console command list IS a host command list: every call of the title is translated on the thread that makes it,
// straight into the host list it records. There is no intermediate recording of ours and no thread that replays
// one (the old layer had both; its "submit thread" was what bound its frame rate). What a call costs here is the
// title's indirect call into our table, a handful of instructions to translate handles or addresses, and the host's
// own virtual call.
//
// The header's inline methods write the console GPU's packets into the list themselves while the list's put pointer
// is below a limit. Our lists keep every limit null, so each of them takes its out-of-line branch: our table.
#include "xs_float_views.h"
#include "xs_sync_diag.h"
#include "xs_dred_views.h"
#include "xs_cbv_words.h"
#include "xs_buffer_uav.h"
#include "xs_format_support.h"
#include "xs_range.h"
#include "xs_todo.h"
#include <vector>
#include <memory>
#include <bit>
#include "xs_cost.h"
#include "xs_test.h"
#include "xs_translate.h"
#include "xl_mem.h"
#include "xshader.h"

namespace xs {

D3D12GraphicsCommandList8_Function_Table list_table;
D3D12CommandAllocator_Function_Table allocator_table;
host::DXGI_FORMAT host_format(DXGI_FORMAT format);

static inline List* L(ID3D12GraphicsCommandList* list) { return static_cast<List*>(list); }
#define H(list) (L(list)->h)

// ---------------------------------------------------------------------------------------------------------------
// Barriers
//
// The title's barriers (ResourceBarrier/X with the PC's legacy structures, Barrier with enhanced ones, and the
// console's SyncTop/BottomOfPipeX) are not given to the host one call at a time. They wait in the list's batch until
// the next call that does work on the host (a draw that reaches the host, a dispatch, a copy, a clear, a query, Close),
// and then go out as ONE host call (one ResourceBarrier for the legacy ones, one Barrier with up to three groups for
// the enhanced ones). On the way:
// - barriers that do nothing on the host are dropped (same state or layout with no sync on either side, resources
//   without a host object or with no state of their own, read-to-read transitions of buffers that are ranges of a
//   pool's buffer);
// - an inverse pair on the same subresources with no host work between (RT -> SRV, SRV -> RT around draws that are
//   left out) cancels when nothing on either side needs ordering (render target to render target, depth to depth,
//   read to read), else becomes one barrier from the first's before to the second's after;
// - barriers on the same buffer (every range of a pool is the pool's one host buffer) and global barriers merge into
//   one with the union of their sync and access;
// - transitions of pool ranges become enhanced BUFFER barriers with the sync and access the two states imply (where
//   OPTIONS12 says the host has enhanced barriers) instead of a full UAV barrier.
// What a barrier batch costs: a compare per host work call (`l->batch->pending`), the translation per barrier, and a
// scan of the pending barriers of the same kind (at most 32) to find a partner.
// XL_BARRIER_BATCH=0 gives every barrier to the host at once, as it comes (the negative control).
// ---------------------------------------------------------------------------------------------------------------
struct BarrierBatch {
    uint32_t pending;          // legacy_n + tex_n + buf_n + glob_n
    uint16_t legacy_n, tex_n, buf_n, glob_n;
    bool legacy_textures;      // legacy transitions of textures are pending (enhanced texture barriers must not pass them)
    host::D3D12_RESOURCE_BARRIER legacy[32];
    host::D3D12_TEXTURE_BARRIER tex[32];
    host::D3D12_BUFFER_BARRIER buf[16];
    host::D3D12_GLOBAL_BARRIER glob[2];
};

static int g_enhanced = -1;   // OPTIONS12.EnhancedBarriersSupported (asked once)
static bool g_batching = true;
static void barriers_start() {
    if (g_enhanced >= 0) {
        return;
    }
    host::D3D12_FEATURE_DATA_D3D12_OPTIONS12 o{};
    const bool ok = SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS12, &o, sizeof o));
    wchar_t value[8];
    g_batching = !(GetEnvironmentVariableW(L"XL_BARRIER_BATCH", value, 8) && value[0] == L'0');
    g_enhanced = ok && o.EnhancedBarriersSupported ? 1 : 0;
    xl::log("d3d12_xs barriers: enhanced barriers %s on the host; batched until the next host work %s",
            g_enhanced ? "supported" : "NOT supported (pool ranges keep UAV barriers)",
            g_batching ? "on" : "off (XL_BARRIER_BATCH=0)");
}

static BarrierBatch* batch_of(List* l) {
    if (!l->batch) {
        l->batch = pool_new<BarrierBatch>();
    }
    return l->batch;
}

// XsTestBarrierLog (xs_test.h): the barriers given to the host, for the module's tests. Off: one byte compare per flush.
static std::atomic<bool> g_test_log;
static SRWLOCK g_test_log_lock = SRWLOCK_INIT;
static XsBarrierRecord g_test_records[1024];
static uint32_t g_test_record_n;
static void test_log(const List* l, const BarrierBatch* b) {
    AcquireSRWLockExclusive(&g_test_log_lock);
    const uint32_t part = l->cut ? l->cut->n : 0;
    auto put = [&](const XsBarrierRecord& r) {
        if (g_test_record_n < 1024) {
            g_test_records[g_test_record_n] = r;
            g_test_records[g_test_record_n++].part = part;
        }
    };
    for (uint32_t i = 0; i < b->legacy_n; i++) {
        const host::D3D12_RESOURCE_BARRIER& in = b->legacy[i];
        XsBarrierRecord r{};
        r.list_type = (uint32_t)l->m_Type;
        r.flags = (uint32_t)in.Flags;
        if (in.Type == host::D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            r.kind = 1;
            r.state_before = (uint32_t)in.Transition.StateBefore;
            r.state_after = (uint32_t)in.Transition.StateAfter;
            r.subresource = in.Transition.Subresource;
            r.resource = in.Transition.pResource;
        } else if (in.Type == host::D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            r.kind = 2;
            r.resource = in.UAV.pResource;
        } else {
            r.kind = 3;
            r.resource = in.Aliasing.pResourceAfter;
        }
        put(r);
    }
    for (uint32_t i = 0; i < b->glob_n; i++) {
        XsBarrierRecord r{4, (uint32_t)l->m_Type, (uint32_t)b->glob[i].SyncBefore, (uint32_t)b->glob[i].SyncAfter,
                          (uint32_t)b->glob[i].AccessBefore, (uint32_t)b->glob[i].AccessAfter};
        put(r);
    }
    for (uint32_t i = 0; i < b->buf_n; i++) {
        XsBarrierRecord r{5, (uint32_t)l->m_Type, (uint32_t)b->buf[i].SyncBefore, (uint32_t)b->buf[i].SyncAfter,
                          (uint32_t)b->buf[i].AccessBefore, (uint32_t)b->buf[i].AccessAfter};
        r.resource = b->buf[i].pResource;
        put(r);
    }
    for (uint32_t i = 0; i < b->tex_n; i++) {
        const host::D3D12_TEXTURE_BARRIER& t = b->tex[i];
        XsBarrierRecord r{6, (uint32_t)l->m_Type, (uint32_t)t.SyncBefore, (uint32_t)t.SyncAfter, (uint32_t)t.AccessBefore,
                          (uint32_t)t.AccessAfter, (int32_t)t.LayoutBefore, (int32_t)t.LayoutAfter};
        r.flags = (uint32_t)t.Flags;
        r.subresource = t.Subresources.IndexOrFirstMipLevel;
        r.resource = t.pResource;
        put(r);
    }
    ReleaseSRWLockExclusive(&g_test_log_lock);
}

// One host call per kind for everything pending.
static void flush_barriers(List* l) {
    // Barriers recorded after a wait that cuts the list belong to the part after it: the cut is made before they go out,
    // also when the batch flushes in the middle of a barrier call (full, or legacy and enhanced texture barriers mixed)
    // or after every call (XL_BARRIER_BATCH=0), not only at the next host work (audit B1, 2026-12-03). record_wait flushes
    // before it sets cut_pending, list_close settles before its flush, list_cut never flushes: no recursion.
    if (l->cut_pending) list_cut_now(l);
    BarrierBatch* b = l->batch;
    SubmitCounters& s = submit_counters;
    if (g_test_log.load(std::memory_order_relaxed)) {
        test_log(l, b);
    }
    l->barriers_out |= (b->legacy_n | b->tex_n | b->buf_n | b->glob_n) != 0;
    if (b->legacy_n) {
        if (probe::on) {
            for (uint32_t i = 0; i < b->legacy_n; i++) {
                if (b->legacy[i].Type == host::D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                    probe::list_note(l->h, "legacy transition (state before, after in the two halves)",
                                     b->legacy[i].Transition.pResource, nullptr,
                                     ((uint32_t)b->legacy[i].Transition.StateBefore & 0xFFFF) << 16 |
                                         ((uint32_t)b->legacy[i].Transition.StateAfter & 0xFFFF));
                }
            }
        }
        l->h->ResourceBarrier(b->legacy_n, b->legacy);
        s.barrier_calls_out.fetch_add(1, std::memory_order_relaxed);
    }
    if (b->tex_n || b->buf_n || b->glob_n) {
        host::D3D12_BARRIER_GROUP g[3];
        UINT32 n = 0;
        if (b->glob_n) {
            g[n].Type = host::D3D12_BARRIER_TYPE_GLOBAL;
            g[n].NumBarriers = b->glob_n;
            g[n++].pGlobalBarriers = b->glob;
        }
        if (b->buf_n) {
            g[n].Type = host::D3D12_BARRIER_TYPE_BUFFER;
            g[n].NumBarriers = b->buf_n;
            g[n++].pBufferBarriers = b->buf;
        }
        if (b->tex_n) {
            g[n].Type = host::D3D12_BARRIER_TYPE_TEXTURE;
            g[n].NumBarriers = b->tex_n;
            g[n++].pTextureBarriers = b->tex;
        }
        if (probe::on) {   // texture barriers by layout (what the driver may have to do to the texture)
            for (uint32_t i = 0; i < b->tex_n; i++) {
                probe::list_note(l->h, "texture barrier (layout before * 256 + after)", b->tex[i].pResource, nullptr,
                                 ((uint32_t)b->tex[i].LayoutBefore & 0xFF) << 8 | ((uint32_t)b->tex[i].LayoutAfter & 0xFF));
            }
        }
        l->h->Barrier(n, g);
        s.barrier_calls_out.fetch_add(1, std::memory_order_relaxed);
    }
    s.barriers_out.fetch_add(b->pending, std::memory_order_relaxed);
    b->pending = 0;
    b->legacy_n = b->tex_n = b->buf_n = b->glob_n = 0;
    b->legacy_textures = false;
    // (work_at_sync stays: resource barriers order their resources only, not the memory a SyncX orders.)
}
// XL_D3D_DRED (xs_core.cpp): before each draw and dispatch a marker that DRED returns as the breadcrumb's context when
// the device is lost: the pipeline (the title's object), and per root parameter how it was served: tables "<parameter>:<entry>"
// with d (direct), r (bind ring), n (null block); "z" when a root view is the zero buffer. Off: one byte compare.
bool g_dred_markers;
const std::vector<Binding>* dred_graphics_bindings(const Pipeline*, uint64_t*, uint64_t*, bool*);
struct DredRootSide {
    struct Arg {
        uint64_t host;
        uint32_t entries;
        uint64_t title;
    };
    Arg args[64]{};
    uint32_t constants[64]{};
    uint64_t known = 0;
};
struct DredRoots {
    DredRootSide sides[2];
};
dred::View dred::bound_view(const List* list, bool compute, uint32_t parameter, uint32_t slot) {
    if (!list->dred_roots || !list->view_heap || parameter >= 64) return {};
    const auto& arg = list->dred_roots->sides[compute].args[parameter];
    if (!arg.host || slot >= arg.entries) return {};
    return dred::read(arg.host + uint64_t(slot) * list->view_heap->host_increment);
}
static DredRootSide& roots(List* l, bool compute = true) {
    if (!l->dred_roots)
        l->dred_roots = new DredRoots{};
    return l->dred_roots->sides[compute];
}
static unsigned constant_base(const RootSignature* root, unsigned index) {
    unsigned off = 0;
    if (!root || index >= root->layout_params)
        return 64;
    for (unsigned i = 0; i < index; ++i)
        if (root->param_kind[i] == kParamConstants)
            off += root->param_values[i];
    return off;
}
static void remember_constants(List* l, bool compute, UINT index, UINT offset, UINT count, const UINT* data) {
    unsigned off = constant_base(compute ? l->root_compute : l->root_graphics, index);
    if (off >= 64 || offset >= 64 - off)
        return;
    auto& r = roots(l, compute);
    for (off += offset; count && off < 64; ++off, --count) {
        r.constants[off] = *data++;
        r.known |= 1ull << off;
    }
}

// The device-loss journal. DRED gives back the breadcrumb operations of a stopped list but (driver 32.0.16.2114, Agility
// 1.620) not the context strings of our markers (BreadcrumbContextsCount 0), so the stopped dispatch had no name. With
// XL_D3D_DRED each marker also gets one record here (what ran: pipeline, program key, job group, counts, how the
// tables were served), per recording; a closed recording is kept, the latest kJournalKept of them, under its host
// list. dred_report (xs_core.cpp) asks for the recording of a stopped host list with as many markers as DRED's
// history has and prints the records around the one in flight. Diagnostic mode only: nothing here runs without
// XL_D3D_DRED (one byte compare per draw as before); bounded by kJournalKept recordings.
namespace {
struct JournalOp {
    bool measured_mesh{};
    Pipeline* pipeline;
    uint64_t first_sample, pixel, argument, count_buffer, arg_offset, count_offset;
    uint64_t dispatch_arg_address; // watched plain DISPATCH only, CPU view before queue submission
    unsigned operation;
    unsigned segment;
    uint32_t samples, omitted;
    uint64_t key;          // the program's key (compute), 0 else
    const JobGroup* group;
    uint32_t x, y, z;      // dispatch: the host's group counts; draws: 0
    uint32_t tables[4];    // dred_tables of the side, parameters 0..3
    uint8_t compute, zero_root, real_threads[3];
    // A view of a depth twin or stencil home among the bindings the program reads through its tables (dred::View::twin
    // of the first such; root views are buffers, never twins; the resource heap's bindless entries are not sampled).
    uint32_t twin;
    uint16_t twin_param, twin_index, twins;
    uint8_t twin_kind;     // 1 SRV, 2 UAV
};
// Independent of list/heap/resource lifetime. Every ring lookup checks its sequence.
struct Sample {
    uint64_t id, at, submitted;
    SIZE_T cpu;
    unsigned parameter, index, cls, kind, type, count;
    bool float_channels, typed_twin;
    uint64_t root_value, known;
    uint32_t values[8], words[8], declared, reflected;
    uint64_t title;
    dred::View before, submission;
};
constexpr size_t kSamples = 1 << 16;
struct Samples {
    std::unique_ptr<Sample[]> entries{new Sample[kSamples]{}};
    uint64_t next = 1;
};
Samples& samples() {
    static Samples s;
    return s;
}
SRWLOCK g_samples_lock = SRWLOCK_INIT;
uint64_t watch_program();
// DRED's descriptor history identifies the dword view (translator 118: stride 4, format UNKNOWN), but its FirstElement
// and NumElements cannot tell us which values controlled a watched dispatch.
static void sample_watched_cbv(uint64_t key, const Binding& b, const dred::View& view) {
    if (b.cls || b.kind != 11 || !view.object || !view.title_bytes_at || view.stride != 4 || view.format != 0) return;
    static std::atomic<unsigned> observations;
    if (observations.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    const auto address = view.title_bytes_at;
    const SIZE_T size = (std::min)(16u, view.elements) * sizeof(uint32_t);
    uint32_t payload[16]{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), payload, size, &read) ||
        read != size) {
        xl::log("d3d12_xs DRED watched CBV %016llx root %u slot %u: recording-time bytes unavailable",
                key, b.root_param, b.table_index);
        return;
    }
    for (unsigned word = 0; word + 4 <= size / 4; word += 4)
        xl::log("d3d12_xs DRED watched CBV %016llx frame %llu root %u slot %u recording-time byte %u: %08x %08x %08x %08x",
                key, counters.frames.load(), b.root_param, b.table_index, word * 4,
                payload[word], payload[word + 1], payload[word + 2], payload[word + 3]);
}
// The op's twin mark (dred::View::twin): the first twin view among its table bindings, and how many. The first 32
// programs that bind one are said once each at recording (which programs read or write the twins at all).
void journal_twin(JournalOp& op, const Binding& b, const dred::View& v) {
    if (!v.twin || !v.object) return;
    if (!op.twins++) {
        op.twin = v.twin;
        op.twin_param = (uint16_t)b.root_param;
        op.twin_index = (uint16_t)(b.table_index < 0xFFFF ? b.table_index : 0xFFFF);
        op.twin_kind = (uint8_t)v.kind;
        static uint64_t said[32];   // (under g_samples_lock: sample_bindings' callers hold it)
        static unsigned n;
        unsigned i = 0;
        while (i < n && said[i] != (op.key ^ v.twin)) ++i;
        if (i == n && n < 32) {
            said[n++] = op.key ^ v.twin;
            xl::log("d3d12_xs DRED twin bound: %s program %016llx (frame %llu) binds a %s of a twin through root parameter %u "
                    "slot %u: title depth format %u, twin host format %u, host %p", op.compute ? "compute" : "graphics",
                    (unsigned long long)op.key, (unsigned long long)counters.frames.load(std::memory_order_relaxed),
                    v.kind == 2 ? "UAV" : "SRV", b.root_param, b.table_index, v.twin & 0xFFFF, v.twin >> 16,
                    (void*)v.object);
        }
    }
}
void sample_bindings(JournalOp& op, List* l, const std::vector<Binding>* bindings) {
    if (!bindings || bindings->empty())
        return;
    AcquireSRWLockExclusive(&g_samples_lock);
    auto& log = samples();
    op.first_sample = log.next;
    const bool watched = op.key && op.key == watch_program();
    const unsigned limit = watched ? 128 : 32;
    const DredRootSide* side = l->dred_roots ? &l->dred_roots->sides[op.compute] : nullptr;
    for (const Binding& b : *bindings) {
        if (op.samples == limit) {
            ++op.omitted;
            // past the cap: still asked whether a twin is bound (the mark must not depend on the sample ring)
            if (side && b.root_param < 64 && b.root_type == 3 && b.cls != 3) {
                const auto arg = side->args[b.root_param];
                if (arg.host && b.table_index < arg.entries) {
                    journal_twin(op, b, dred::read(arg.host + SIZE_T(b.table_index) * g_host.increment[0]));
                }
            }
            continue;
        }
        auto& v = log.entries[log.next % kSamples];
        v = {};
        v.id = log.next++;
        v.at = dred::stamp();
        v.parameter = b.root_param;
        v.index = b.table_index;
        v.cls = b.cls;
        v.kind = b.kind;
        v.float_channels = b.float_typed != 0;
        v.typed_twin = b.channel_class != 0;
        v.type = b.root_type;
        const DredRootSide* r = l->dred_roots ? &l->dred_roots->sides[op.compute] : nullptr;
        if (r && b.root_param < 64) {
            auto arg = r->args[b.root_param];
            if (b.root_type == 3 && b.cls != 3 && arg.host && b.table_index < arg.entries) {
                v.cpu = arg.host + SIZE_T(b.table_index) * g_host.increment[0];
                v.before = dred::read(v.cpu);
                journal_twin(op, b, v.before);
                const auto* root = op.compute ? l->root_compute : l->root_graphics;
                if (root && b.root_param < root->params && root->table_span) {
                    v.declared = root->table_span[b.root_param];
                    v.reflected = root->read_span[b.root_param].load(std::memory_order_relaxed);
                }
                if (arg.title && watched) {
                    if (op.compute) sample_watched_cbv(op.key, b, v.before);
                    auto* heap = heap_of(arg.title);
                    if (heap && heap->tag_gen && b.table_index < heap->count - heap_index(heap, arg.title)) {
                        v.title = arg.title + uint64_t(b.table_index) * 32;
                        memcpy(v.words, (const void*)v.title, sizeof v.words);
                    }
                }
            } else if (b.root_type == 1) {
                v.root_value = arg.host;
            } else if (b.root_type == 0) {
                unsigned off = constant_base(op.compute ? l->root_compute : l->root_graphics, b.root_param);
                for (; v.count < b.count && v.count < 8 && off < 64; ++off, ++v.count) {
                    v.values[v.count] = r->constants[off];
                    if ((r->known >> off) & 1)
                        v.known |= 1ull << v.count;
                }
            }
        }
        ++op.samples;
    }
    ReleaseSRWLockExclusive(&g_samples_lock);
}
void sample_submit(const JournalOp& op, uint64_t stamp) {
    for (unsigned i = 0; i < op.samples; ++i) {
        auto id = op.first_sample + i;
        auto& v = samples().entries[id % kSamples];
        if (v.id != id)
            continue;
        v.submitted = stamp;
        if (v.cpu)
            v.submission = dred::read(v.cpu);
    }
}
// A selected compute program can be inspected before execution. Stop the diagnostic run if
// its reflected class/dimension disagrees with a known descriptor at the point of submission.
uint64_t watch_program() {
    static const uint64_t key = [] {
        wchar_t value[24];
        return GetEnvironmentVariableW(L"XL_D3D_DRED_PROGRAM", value, 24) ? _wcstoui64(value, nullptr, 16) : 0ull;
    }();
    return key;
}
bool known_mismatch(const Sample& s) {
    const auto& v = s.submission;
    if (s.type != 3 || !v.kind || !s.cpu || s.cls > 1)
        return false;
    const auto ended = dred::destroyed_at(v);
    const auto counter_end = v.counter ? dred::destroyed_at(v.counter_life) : 0;
    if ((ended && ended <= s.submitted) || (counter_end && counter_end <= s.submitted))
        return true;
    if (v.kind != s.cls + 1)
        return true;
    // For implicit views the runtime derives the dimension. Leave those to GPU validation.
    if (v.dimension == ~0u)
        return false;
    if (s.kind == 11 || s.kind == 12 || s.kind == 10)   // (kind 11 expects a dword view: translator 118)
        return v.dimension != 1 || (s.kind == 11 && (v.stride != 4 || v.format != 0));
    if ((s.kind == 2 && v.dimension == 4) || (s.kind == 4 && v.dimension == 8)) {
        const int channels = known_float_channels((host::DXGI_FORMAT)v.format);
        return channels >= 0 && !s.typed_twin && (channels != 0) != s.float_channels;
    }
    if (s.kind == 2)
        return v.dimension != 4; // Texture2D in both the host SRV and UAV enums
    if (s.kind == 4)
        return v.dimension != 8; // Texture3D
    return false;
}
void sample_print(const JournalOp& op) {
    if (!op.samples)
        return;
    AcquireSRWLockShared(&g_samples_lock);
    unsigned lost = 0;
    for (unsigned i = 0; i < op.samples; ++i) {
        auto id = op.first_sample + i;
        auto& v = samples().entries[id % kSamples];
        if (v.id != id) {
            ++lost;
            continue;
        }
        xl::log("d3d12_xs DRED binding: param %u index %u class %u kind %u root type %u float channels %u, host slot %p "
                "root VA %#llx constants mask %#llx (%u shown) %x %x %x %x %x %x %x %x",
                v.parameter, v.index, v.cls, v.kind, v.type, (unsigned)v.float_channels, (void*)v.cpu, v.root_value, v.known, v.count, v.values[0],
                v.values[1], v.values[2], v.values[3], v.values[4], v.values[5], v.values[6], v.values[7]);
        if (v.cpu) {
            if (v.title)
                xl::log("d3d12_xs DRED title slot %p declared/reflected span %u/%u, words at recording %08x %08x %08x %08x "
                        "%08x %08x %08x %08x",
                        (void*)v.title, v.declared, v.reflected, v.words[0], v.words[1], v.words[2], v.words[3], v.words[4],
                        v.words[5], v.words[6], v.words[7]);
            xl::log("d3d12_xs DRED binding snapshots in order: record, submit, report");
            dred::print(v.before, v.submitted, v.at);
            dred::print(v.submission, v.submitted, v.submitted);
            const auto latest = dred::read(v.cpu);
            dred::print(latest, v.submitted, dred::stamp());
            xl::log("d3d12_xs DRED descriptor revision stable since submit: %s",
                    latest.kind && latest.version == v.submission.version ? "yes" : "changed or unknown");
        }
    }
    xl::log("d3d12_xs DRED bindings: %u retained, %u aged out, %u over per-op cap", op.samples - lost, lost, op.omitted);
    ReleaseSRWLockShared(&g_samples_lock);
}
struct JournalRecording {
    sync_diag::Part parts[kCutHosts]{};
    uint32_t part_count = 0, timeline_id = 0;
    uint64_t frame = 0, id = 0, submitted = 0;
    unsigned executions = 0, queue = 0;
    std::vector<JournalOp> ops;
};
const uint32_t kJournalKept = 2048;
SRWLOCK g_journal_lock = SRWLOCK_INIT;
std::vector<JournalRecording>* g_journal_kept;
uint64_t g_journal_next;
// The recording a list is being written (List::dred_journal: one thread records a list at a time, the D3D12 rule).
// The list is closed (or reset without a close): its records are kept under its host list.
void journal_close(List* l) {
    std::vector<JournalOp>* ops = (std::vector<JournalOp>*)l->dred_journal;
    if (!ops || ops->empty()) {
        return;
    }
    AcquireSRWLockExclusive(&g_journal_lock);
    if (!g_journal_kept) {
        g_journal_kept = new std::vector<JournalRecording>(kJournalKept);
    }
    JournalRecording& r = (*g_journal_kept)[g_journal_next++ % kJournalKept];
    r.id = l->dred_record = g_journal_next;
    r.submitted = 0;
    r.executions = 0;
    r.part_count = l->cut ? l->cut->n + 1u : 1u;
    r.timeline_id = (uint32_t)(((uintptr_t)l >> 4) & 0xFFFFFF);
    uint32_t first = 0;
    for (uint32_t seg = 0; seg < r.part_count; ++seg) {
        auto& part = r.parts[seg];
        part = {};
        part.host = l->cut && l->cut->n ? l->cut->hosts[seg] : l->h;
        sync_diag::range(part, first, seg, *ops);
    }
    r.frame = counters.frames.load(std::memory_order_relaxed);
    r.ops.swap(*ops);   // (the slot's old records go back to the list: their memory is used again)
    ReleaseSRWLockExclusive(&g_journal_lock);
    ops->clear();
}
void journal_op(List* l, bool compute, uint32_t x, uint32_t y, uint32_t z, unsigned operation) {
    if (!l->dred_journal) {
        l->dred_journal = new std::vector<JournalOp>();
    }
    std::vector<JournalOp>* ops = (std::vector<JournalOp>*)l->dred_journal;
    JournalOp op{};
    Pipeline* p = compute ? l->compute_pipeline : l->graphics_pipeline;
    Pipeline* base = p && p->base ? p->base : p;
    op.pipeline = p;
    op.key = base ? base->key : 0;
    op.group = base ? base->group : nullptr;
    op.x = x, op.y = y, op.z = z;
    memcpy(op.tables, compute ? l->dred_tables[1] : l->dred_tables[0], sizeof op.tables);
    op.compute = compute;
    op.operation = operation;
    op.segment = l->cut ? l->cut->n : 0;
    op.zero_root = compute ? l->root_zero_compute : l->root_zero_graphics;
    for (int i = 0; i < 3 && base; i++) {
        op.real_threads[i] = (uint8_t)(base->threads[i] < 255 ? base->threads[i] : 255);
    }
    if (compute && base && base->dred_reflection) {
        sample_bindings(op, l, &static_cast<const Reflection*>(base->dred_reflection)->bindings);
    } else if (!compute && base) {
        const auto* bindings = dred_graphics_bindings(base, &op.key, &op.pixel, &op.measured_mesh);
        sample_bindings(op, l, bindings);
    }
    ops->push_back(op);
}
}  // namespace
void dred_submitting(List* l, Queue* q, uint32_t seg) {
    if (!l->dred_record)
        return;
    AcquireSRWLockExclusive(&g_journal_lock);
    auto& r = (*g_journal_kept)[(l->dred_record - 1) % kJournalKept];
    if (r.id == l->dred_record && seg < r.part_count) {
        auto& part = r.parts[seg];
        r.queue = q->serial;
        r.submitted = part.submitted = dred::stamp();
        if (!seg) ++r.executions;
        part.queue = q->serial;
        ++part.executions;
        part.progress = q->progress_value;
        part.progress_done = q->progress->GetCompletedValue();
        part.gate = q->gate_value;
        part.gate_done = q->gate->GetCompletedValue();
        // Optional compact persistent breadcrumb identity for async and split lists even if the ring ages out.
        // (Capped: the first 4096 parts; review of 5430621, point 4.)
        static const bool trace_parts = GetEnvironmentVariableW(L"XL_D3D_DRED_PARTS", nullptr, 0) != 0;
        static unsigned parts_said;
        if (trace_parts && (r.part_count > 1 || q->desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE) && parts_said++ < 4096) {
            xl::log("d3d12_xs DRED part: record %llu frame %llu timeline list %u part %u/%u host %p queue %u host queue %p submit %llu progress %llu/%llu gate %llu/%llu markers %u",
                    r.id, r.frame, r.timeline_id, seg, r.part_count, part.host, part.queue, q->h, part.submitted,
                    part.progress_done, part.progress, part.gate_done, part.gate, part.count);
            // The first stopped dispatch is usually near the head; the full ring/context retains later keys.
            for (uint32_t i = 0; i < part.count && i < 8; ++i) {
                const auto& op = r.ops[part.first + i];
                xl::log("d3d12_xs DRED part key: record %llu part %u marker %u op %u key %016llx pixel %016llx counts %u %u %u",
                        r.id, seg, i, op.operation, op.key, op.pixel, op.x, op.y, op.z);
            }
        }
        const JournalOp* inspected[2]{};
        const JournalOp* rejected = nullptr;
        AcquireSRWLockExclusive(&g_samples_lock);
        for (uint32_t i = part.first; i < part.first + part.count; ++i) {
            auto& op = r.ops[i];
            sample_submit(op, part.submitted);
            static const bool audit_channels = GetEnvironmentVariableW(L"XL_D3D_DRED_CHANNELS", nullptr, 0) != 0;
            if (audit_channels && op.compute) {
                // Already under the DRED sample lock. Report each observed incompatible texture once.
                struct Seen { uint64_t program; uint32_t root, slot, format; };
                static Seen seen[64]{};
                static unsigned count;
                for (unsigned i = 0; i < op.samples && count < 64; ++i) {
                    const auto id = op.first_sample + i;
                    const auto& s = samples().entries[id % kSamples];
                    const auto& v = s.submission;
                    if (s.id != id || !v.object || s.type != 3 || s.cls > 1 || v.kind != s.cls + 1 ||
                        !((s.kind == 2 && v.dimension == 4) || (s.kind == 4 && v.dimension == 8))) continue;
                    const int actual = known_float_channels((host::DXGI_FORMAT)v.format);
                    if (actual < 0 || s.typed_twin || (actual != 0) == s.float_channels) continue;
                    unsigned j = 0;
                    while (j < count && !(seen[j].program == op.key && seen[j].root == s.parameter &&
                          seen[j].slot == s.index && seen[j].format == v.format)) ++j;
                    if (j < count) continue;
                    seen[count++] = {op.key, s.parameter, s.index, v.format};
                    xl::log("d3d12_xs DRED channel mismatch %016llx frame %llu root %u slot %u class %u kind %u float %u view format %u",
                            op.key, r.frame, s.parameter, s.index, s.cls, s.kind, s.float_channels, v.format);
                }
            }
            if (!op.measured_mesh && (!op.key || op.key != watch_program()))
                continue;
            if (op.measured_mesh && !q->mesh_key && op.operation == host::D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH) {
                static const unsigned groups = [] {
                    wchar_t value[12]{};
                    return GetEnvironmentVariableW(L"XL_D3D_DRED_MESH_GROUPS", value, 12) ? unsigned(_wtoi(value)) : 0u;
                }();
                if (groups && op.x == groups && op.y == 1 && op.z == 1) {
                    q->mesh_key = op.key;
                    q->mesh_pixel = op.pixel;
                    q->mesh_record = r.id;
                    q->mesh_groups = op.x;
                }
            }
            inspected[op.measured_mesh] = &op;
            bool mismatch = false;
            static const bool measured_compute = GetEnvironmentVariableW(L"XL_D3D_DRED_FLOAT_TABLE", nullptr, 0) != 0;
            const bool measured = op.measured_mesh || measured_compute;
            mismatch |= measured && (!op.samples || op.omitted);
            for (unsigned i = 0; i < op.samples; ++i) {
                auto id = op.first_sample + i;
                const auto& v = samples().entries[id % kSamples];
                mismatch |= v.id == id && known_mismatch(v);
                if (measured && (v.id != id || (v.type == 3 && v.cls <= 1 &&
                    (!v.cpu || !v.submission.kind || v.submission.dimension == ~0u || v.before.version != v.submission.version ||
                     (v.submission.object && (!v.submission.life || dred::destroyed_at(v.submission))) ||
                     (v.kind == 2 && known_float_channels((host::DXGI_FORMAT)v.submission.format) < 0)))))
                    mismatch = true;
            }
            if (mismatch) {
                rejected = &op;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_samples_lock);
        static std::atomic<unsigned> inspected_submits[2]{};
        for (const auto* op : inspected) {
            if (!op || (op != rejected && inspected_submits[op->measured_mesh].fetch_add(1) >= 2))
                continue;
            xl::log("d3d12_xs DRED inspected program %016llx frame %llu recording %llu submit %llu queue %u, mismatch %u",
                    op->key, r.frame, r.id, r.submitted, r.queue, (unsigned)(op == rejected));
            sample_print(*op);
            if (op->dispatch_arg_address) {
                uint32_t groups[3];
                SIZE_T bytes = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (const void*)op->dispatch_arg_address, groups, sizeof groups, &bytes) &&
                    bytes == sizeof groups)
                    xl::log("d3d12_xs DRED watched indirect CPU words before submit at %#llx: %u %u %u (GPU producer may still be pending)",
                            op->dispatch_arg_address, groups[0], groups[1], groups[2]);
            }
            if (op == rejected) {
                xl::log("d3d12_xs DRED inspected program: stopping before submitting incompatible descriptor");
                TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
            }
            static const bool stop = GetEnvironmentVariableW(L"XL_D3D_DRED_STOP_PROGRAM", nullptr, 0) != 0;
            if (stop && op->key && op->key == watch_program()) {
                xl::log("d3d12_xs DRED watched program captured: ending the diagnostic before submission");
                TerminateProcess(GetCurrentProcess(), ERROR_SUCCESS);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_journal_lock);
}
void dred_journal_print(const void* host_list, uint32_t markers, uint32_t done,
                        const host::D3D12_AUTO_BREADCRUMB_NODE1* node) {
    AcquireSRWLockShared(&g_journal_lock);
    const JournalRecording* found = nullptr;
    const sync_diag::Part* found_part = nullptr;
    unsigned found_seg = 0, matches = 0;
    for (uint32_t i = 0; g_journal_kept && i < kJournalKept; i++) {
        const JournalRecording& r = (*g_journal_kept)[i];
        for (uint32_t seg = 0; seg < r.part_count; ++seg) {
            const auto& part = r.parts[seg];
            if (!sync_diag::matches(part, host_list, markers, r.ops,
                    node ? node->BreadcrumbCount : 0, node ? node->pCommandHistory : nullptr,
                    host::D3D12_AUTO_BREADCRUMB_OP_SETMARKER)) continue;
            ++matches;
            if (found_part && found_part->submitted >= part.submitted) continue;
            found = &r;
            found_part = &part;
            found_seg = seg;
        }
    }
    if (!found) {
        xl::log("d3d12_xs journal: no recording of host list %p with %u draws and dispatches is kept", host_list, markers);
    } else {
        xl::log("d3d12_xs journal: host list %p, recorded in frame %llu, %u draws and dispatches, %u done before the "
                "one in flight:", host_list, found->frame, markers, done);
        xl::log("d3d12_xs DRED recording %llu part %u/%u queue serial %u submit %llu executions %u matching retained recordings %u%s",
                found->id, found_seg, found->part_count, found_part->queue, found_part->submitted,
                found_part->executions, matches, matches > 1 ? " (latest candidate, ambiguous)" : "");
        xl::log("d3d12_xs DRED part submit: timeline list %u progress %llu/%llu gate %llu/%llu (completed/issued before Execute)",
                found->timeline_id, found_part->progress_done, found_part->progress, found_part->gate_done, found_part->gate);
        for (uint32_t i = done > 3 ? done - 3 : 0; i < markers && i < done + 3; i++) {
            const JournalOp& o = found->ops[found_part->first + i];
            char tables[96] = "";
            for (int t = 0; t < 4; t++) {
                if (o.tables[t]) {
                    static const char how[4] = {'d', 'r', 'n', '?'};
                    sprintf_s(tables + strlen(tables), sizeof tables - strlen(tables), " %d:%u%c", t,
                              o.tables[t] & 0x1FFFFFFF, how[o.tables[t] >> 30]);
                }
            }
            xl::log("d3d12_xs journal:   %s #%u %s pipeline %p program %016llx%s%s, counts %u %u %u (group size %u %u "
                    "%u), tables%s%s", i == done ? "->" : "  ", i, o.compute ? "dispatch" : "draw", o.pipeline,
                    (unsigned long long)o.key, o.group ? " of job group " : "", o.group ? o.group->name : "", o.x, o.y,
                    o.z, o.real_threads[0], o.real_threads[1], o.real_threads[2], tables[0] ? tables : " none",
                    o.zero_root ? ", a root view is the zero buffer" : "");
            if (o.twins) {
                xl::log("d3d12_xs journal:      #%u binds %u view(s) of depth twins; the first: %s, root parameter %u slot %u, "
                        "title depth format %u, twin host format %u", i, (unsigned)o.twins, o.twin_kind == 2 ? "UAV" : "SRV",
                        (unsigned)o.twin_param, (unsigned)o.twin_index, o.twin & 0xFFFF, o.twin >> 16);
            }
            if (i == done) {
                xl::log("d3d12_xs DRED op %u, pixel %016llx, indirect argument host object %p+%llu, count object %p+%llu",
                        o.operation, o.pixel, (void*)o.argument, o.arg_offset, (void*)o.count_buffer, o.count_offset);
                sample_print(o);
            }
        }
    }
    ReleaseSRWLockShared(&g_journal_lock);
}
// The gate classifier's diagnostics (xs_sync.cpp, at a stall, outside its lock): the oldest part queue `serial` was
// given whose progress value before its Execute is not yet passed, i.e. the part the queue executes now (or the first
// not known to be done), with its first four operations' program keys.
void dred_part_in_flight(uint32_t serial, uint64_t completed, char* text, size_t size) {
    text[0] = 0;
    if (!g_dred_markers) {
        return;
    }
    AcquireSRWLockShared(&g_journal_lock);
    const JournalRecording* found = nullptr;
    const sync_diag::Part* found_part = nullptr;
    unsigned found_seg = 0;
    for (uint32_t i = 0; g_journal_kept && i < kJournalKept; i++) {
        const JournalRecording& r = (*g_journal_kept)[i];
        for (uint32_t seg = 0; seg < r.part_count; ++seg) {
            const auto& part = r.parts[seg];
            if (part.queue != serial || !part.submitted || part.progress < completed) continue;
            if (found_part && found_part->submitted <= part.submitted) continue;
            found = &r;
            found_part = &part;
            found_seg = seg;
        }
    }
    if (found) {
        int n = _snprintf_s(text, size, _TRUNCATE, "in flight: DRED record %llu part %u/%u (frame %llu, %u markers, "
                            "progress before it %llu, completed then %llu) keys",
                            found->id, found_seg, found->part_count, found->frame, found_part->count,
                            found_part->progress, found_part->progress_done);
        for (uint32_t k = 0; k < found_part->count && k < 4 && n > 0 && (size_t)n < size; ++k) {
            const JournalOp& o = found->ops[found_part->first + k];
            const int m = _snprintf_s(text + n, size - n, _TRUNCATE, " %016llx(%u:%ux%ux%u)", o.key, o.operation, o.x, o.y,
                                      o.z);
            n = m < 0 ? -1 : n + m;
        }
    } else {
        _snprintf_s(text, size, _TRUNCATE, "no DRED part of it kept past its completed point");
    }
    ReleaseSRWLockShared(&g_journal_lock);
}
void dred_journal_print_latest(const void* host_list, uint32_t limit) {
    uint32_t markers = ~0u;
    AcquireSRWLockShared(&g_journal_lock);
    uint64_t frame = 0;
    for (uint32_t i = 0; g_journal_kept && i < kJournalKept; i++) {
        const JournalRecording& r = (*g_journal_kept)[i];
        for (uint32_t seg = 0; seg < r.part_count; ++seg) {
            const auto& part = r.parts[seg];
            if (part.host == host_list && part.submitted && part.submitted >= frame) {
                markers = part.count;
                frame = part.submitted;
            }
        }
    }
    ReleaseSRWLockShared(&g_journal_lock);
    if (markers == ~0u) {
        xl::log("d3d12_xs journal: no recording of host list %p is kept (XL_D3D_DRED=1 keeps them)", host_list);
        return;
    }
    for (uint32_t done = 3; done < markers + 3 && done < limit + 3; done += 6) {   // (the printer shows done-3 .. done+2)
        dred_journal_print(host_list, markers, done);
    }
    if (!markers) {
        xl::log("d3d12_xs journal: host list %p: its latest recording has no draw and no dispatch", host_list);
    }
}
static void dred_marker(List* l, bool compute, uint32_t x = 0, uint32_t y = 0, uint32_t z = 0, unsigned operation = 0) {
    if (!operation)
        operation = compute ? host::D3D12_AUTO_BREADCRUMB_OP_DISPATCH : host::D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED;
    journal_op(l, compute, x, y, z, operation);
    wchar_t text[160];
    const auto& op = static_cast<std::vector<JournalOp>*>(l->dred_journal)->back();
    int n = swprintf_s(text, L"%ls key %016llx pixel %016llx part %u %p", compute ? L"dispatch" : L"draw",
                       op.key, op.pixel, op.segment, compute ? (void*)l->compute_pipeline : (void*)l->graphics_pipeline);
    const uint32_t* t = compute ? l->dred_tables[1] : l->dred_tables[0];
    for (int i = 0; i < 8 && n > 0 && n < 140; i++) {
        if (t[i]) {
            static const wchar_t how[4] = {L'd', L'r', L'n', L'?'};
            n += swprintf_s(text + n, 160 - n, L" %d:%u%lc", i, t[i] & 0x1FFFFFFF, how[t[i] >> 30]);
        }
    }
    if (n > 0 && n < 157 && (compute ? l->root_zero_compute : l->root_zero_graphics)) {
        swprintf_s(text + n, 160 - n, L" z");
    }
    l->h->SetMarker(0, text, (UINT)((wcslen(text) + 1) * sizeof(wchar_t)));
}
void dred_mesh(List* l, UINT x, UINT y, UINT z) {
    dred_marker(l, false, x, y, z, host::D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH);
}
// Every host call that reads or writes memory comes through here first.
static inline void work(List* l) {
    if (l->cut_pending) {
        list_cut_now(l);   // a write after work, then a wait, then this: the second part begins here (xs_cut.cpp)
    }
    if (l->batch && l->batch->pending) {
        flush_barriers(l);
    }
    l->host_work++;
}
// The same for host calls made outside this file (xs_gfxpipe.cpp: DispatchMesh).
void list_work(List* l) { work(l); }
void list_flush_barriers(List* l) {
    if (l->batch && l->batch->pending) flush_barriers(l);
}
// The end of a barrier call of the title: without batching (XL_BARRIER_BATCH=0) everything goes out now.
static inline void barriers_done(List* l) {
    if (!g_batching && l->batch && l->batch->pending) {
        flush_barriers(l);
    }
}

static const uint32_t kWriteAccess = host::D3D12_BARRIER_ACCESS_RENDER_TARGET | host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                                     host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | host::D3D12_BARRIER_ACCESS_STREAM_OUTPUT |
                                     host::D3D12_BARRIER_ACCESS_COPY_DEST | host::D3D12_BARRIER_ACCESS_RESOLVE_DEST |
                                     host::D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE |
                                     0x40000 | 0x100000 | 0x400000;   // video decode / process / encode writes
// Whether the work before a barrier and the work after it need no ordering on the host: nothing on one side, read to
// read, or render-target / depth writes that the rasterizer orders by itself.
static bool no_hazard(uint32_t sync_before, uint32_t access_before, uint32_t sync_after, uint32_t access_after) {
    const uint32_t none = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
    if (!sync_before || !sync_after || (access_before & none) || (access_after & none)) {
        return true;
    }
    if (!access_before || !access_after) {
        return false;   // COMMON: whatever the layout allows, writes included
    }
    if (!(access_before & kWriteAccess) && !(access_after & kWriteAccess)) {
        return true;
    }
    const uint32_t rt = host::D3D12_BARRIER_ACCESS_RENDER_TARGET;
    const uint32_t ds = host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
    return (access_before == rt && access_after == rt) || (!(access_before & ~ds) && !(access_after & ~ds));
}

// Sync and access a legacy state implies, for an enhanced buffer barrier (buffers have no layout).
static void state_scope(uint32_t state, uint32_t* sync, uint32_t* access) {
    struct Row { uint32_t state, sync, access; };
    static const Row rows[] = {
        {0x1, host::D3D12_BARRIER_SYNC_ALL_SHADING, host::D3D12_BARRIER_ACCESS_VERTEX_BUFFER | host::D3D12_BARRIER_ACCESS_CONSTANT_BUFFER},
        {0x2, host::D3D12_BARRIER_SYNC_INDEX_INPUT, host::D3D12_BARRIER_ACCESS_INDEX_BUFFER},
        {0x8, host::D3D12_BARRIER_SYNC_ALL_SHADING, host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS},
        {0x40, host::D3D12_BARRIER_SYNC_NON_PIXEL_SHADING, host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE},
        {0x80, host::D3D12_BARRIER_SYNC_PIXEL_SHADING, host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE},
        {0x100, host::D3D12_BARRIER_SYNC_VERTEX_SHADING, host::D3D12_BARRIER_ACCESS_STREAM_OUTPUT},
        {0x200, host::D3D12_BARRIER_SYNC_EXECUTE_INDIRECT, host::D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT},
        {0x400, host::D3D12_BARRIER_SYNC_COPY, host::D3D12_BARRIER_ACCESS_COPY_DEST},
        {0x800, host::D3D12_BARRIER_SYNC_COPY, host::D3D12_BARRIER_ACCESS_COPY_SOURCE},
        {0x1000, host::D3D12_BARRIER_SYNC_RESOLVE, host::D3D12_BARRIER_ACCESS_RESOLVE_DEST},
        {0x2000, host::D3D12_BARRIER_SYNC_RESOLVE, host::D3D12_BARRIER_ACCESS_RESOLVE_SOURCE},
        {0x400000, host::D3D12_BARRIER_SYNC_ALL, host::D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ |
                                                  host::D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE},
    };
    *sync = *access = 0;
    if (!state) {   // COMMON: any earlier or later use
        *sync = host::D3D12_BARRIER_SYNC_ALL;
        *access = host::D3D12_BARRIER_ACCESS_COMMON;
        return;
    }
    for (const Row& r : rows) {
        if (state & r.state) {
            *sync |= r.sync;
            *access |= r.access;
        }
    }
    if (!*sync) {   // a state no buffer has: the whole pipe
        *sync = host::D3D12_BARRIER_SYNC_ALL;
        *access = host::D3D12_BARRIER_ACCESS_COMMON;
    }
}
static const uint32_t kReadStates = 0x1 | 0x2 | 0x40 | 0x80 | 0x200 | 0x800 | 0x2000 | 0x10000;
static const uint32_t kGraphicsSync = host::D3D12_BARRIER_SYNC_DRAW | host::D3D12_BARRIER_SYNC_INDEX_INPUT |
                                      host::D3D12_BARRIER_SYNC_VERTEX_SHADING | host::D3D12_BARRIER_SYNC_PIXEL_SHADING |
                                      host::D3D12_BARRIER_SYNC_DEPTH_STENCIL | host::D3D12_BARRIER_SYNC_RENDER_TARGET |
                                      host::D3D12_BARRIER_SYNC_NON_PIXEL_SHADING;
// What a queue of the list's kind may name: graphics stages become compute shading on compute lists.
static inline uint32_t sync_for(const List* l, uint32_t sync) {
    if (l->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE && (sync & kGraphicsSync)) {
        sync = (sync & ~kGraphicsSync) | host::D3D12_BARRIER_SYNC_COMPUTE_SHADING;
    }
    return sync;
}

// What the host lets each list type name (its debug layer: #1331, #1332 for enhanced barriers, #537 for states). A
// compute list has no input assembler, rasterizer or output merger; a copy list only copies.
static const uint32_t kComputeAccess =
    host::D3D12_BARRIER_ACCESS_CONSTANT_BUFFER | host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
    host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE | host::D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT |
    host::D3D12_BARRIER_ACCESS_COPY_DEST | host::D3D12_BARRIER_ACCESS_COPY_SOURCE |
    host::D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ |
    host::D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
static const uint32_t kCopyAccess = host::D3D12_BARRIER_ACCESS_COPY_DEST | host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
static const uint32_t kComputeStates = 0x1 | 0x8 | 0x40 | 0x200 | 0x400 | 0x800 | 0x400000;
static const uint32_t kCopyStates = 0x400 | 0x800;
static void list_type_said(const List* l, const char* what, uint32_t a, uint32_t b) {
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8) {
        xl::log("d3d12_xs barriers: on a %s list, %s (%#x -> %#x): the host has no such barrier on that list type",
                l->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "copy", what, a, b);
    }
}
// One side (sync, access) of a buffer barrier made from a legacy state, fitted to the list type: graphics stages become
// compute shading on compute lists; a side that names an access the list type does not have becomes the whole pipe
// (SYNC_ALL / ACCESS_COMMON: correct, only less precise) instead of a barrier the host refuses at Close.
static void buffer_side_for(const List* l, uint32_t* sync, uint32_t* access) {
    if (l->m_Type != D3D12_COMMAND_LIST_TYPE_COMPUTE && l->m_Type != D3D12_COMMAND_LIST_TYPE_COPY) {
        return;
    }
    const bool copy = l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY;
    const uint32_t allowed = copy ? kCopyAccess : kComputeAccess;
    if (*access && (*access & ~allowed)) {
        *sync = host::D3D12_BARRIER_SYNC_ALL;
        *access = host::D3D12_BARRIER_ACCESS_COMMON;
        submit_counters.barriers_list_type.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (copy) {
        *sync = *access ? host::D3D12_BARRIER_SYNC_COPY : host::D3D12_BARRIER_SYNC_ALL;
    } else {
        *sync = sync_for(l, *sync);
    }
}

static void add_buffer(List* l, const host::D3D12_BUFFER_BARRIER& in) {
    SubmitCounters& s = submit_counters;
    if ((!in.SyncBefore && !in.SyncAfter) || ((in.AccessBefore & host::D3D12_BARRIER_ACCESS_NO_ACCESS) &&
                                              (in.AccessAfter & host::D3D12_BARRIER_ACCESS_NO_ACCESS))) {
        s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    BarrierBatch* b = batch_of(l);
    if (g_batching) {
        for (uint32_t i = 0; i < b->buf_n; i++) {
            host::D3D12_BUFFER_BARRIER& p = b->buf[i];
            if (p.pResource == in.pResource) {   // the same buffer (buffer barriers here are whole): one barrier, the union
                const uint32_t none = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
                // ACCESS_COMMON (0) with a sync means every access: the union of it with anything is COMMON.
                const bool common_before = (!p.AccessBefore && p.SyncBefore) || (!in.AccessBefore && in.SyncBefore);
                const bool common_after = (!p.AccessAfter && p.SyncAfter) || (!in.AccessAfter && in.SyncAfter);
                p.SyncBefore = (host::D3D12_BARRIER_SYNC)(p.SyncBefore | in.SyncBefore);
                p.SyncAfter = (host::D3D12_BARRIER_SYNC)(p.SyncAfter | in.SyncAfter);
                p.AccessBefore = (host::D3D12_BARRIER_ACCESS)((p.AccessBefore | in.AccessBefore) &
                                                              ((p.AccessBefore & in.AccessBefore & none) ? ~0u : ~none));
                p.AccessAfter = (host::D3D12_BARRIER_ACCESS)((p.AccessAfter | in.AccessAfter) &
                                                             ((p.AccessAfter & in.AccessAfter & none) ? ~0u : ~none));
                if (common_before) {
                    p.AccessBefore = host::D3D12_BARRIER_ACCESS_COMMON;
                }
                if (common_after) {
                    p.AccessAfter = host::D3D12_BARRIER_ACCESS_COMMON;
                }
                if (!p.SyncBefore) {
                    p.AccessBefore = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
                }
                if (!p.SyncAfter) {
                    p.AccessAfter = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
                }
                s.barriers_merged.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
    if (b->buf_n == 16) {
        flush_barriers(l);
    }
    b->buf[b->buf_n++] = in;
    b->pending++;
}

// The host's rule for global barriers: ACCESS_COMMON on one side needs it on the other (#1331).
static void global_common(host::D3D12_GLOBAL_BARRIER& g) {
    if ((!g.AccessBefore && g.SyncBefore) || (!g.AccessAfter && g.SyncAfter)) {
        g.AccessBefore = g.AccessAfter = host::D3D12_BARRIER_ACCESS_COMMON;
    }
}
static void add_global(List* l, const host::D3D12_GLOBAL_BARRIER& given) {
    BarrierBatch* b = batch_of(l);
    host::D3D12_GLOBAL_BARRIER in = given;
    global_common(in);
    if (g_batching && b->glob_n) {   // one global barrier: the union (COMMON, every access, wins)
        host::D3D12_GLOBAL_BARRIER& p = b->glob[0];
        const bool common_before = (!p.AccessBefore && p.SyncBefore) || (!in.AccessBefore && in.SyncBefore);
        const bool common_after = (!p.AccessAfter && p.SyncAfter) || (!in.AccessAfter && in.SyncAfter);
        p.SyncBefore = (host::D3D12_BARRIER_SYNC)(p.SyncBefore | in.SyncBefore);
        p.SyncAfter = (host::D3D12_BARRIER_SYNC)(p.SyncAfter | in.SyncAfter);
        p.AccessBefore = (host::D3D12_BARRIER_ACCESS)((p.AccessBefore | in.AccessBefore) & ~host::D3D12_BARRIER_ACCESS_NO_ACCESS);
        p.AccessAfter = (host::D3D12_BARRIER_ACCESS)((p.AccessAfter | in.AccessAfter) & ~host::D3D12_BARRIER_ACCESS_NO_ACCESS);
        if (common_before) {
            p.AccessBefore = host::D3D12_BARRIER_ACCESS_COMMON;
        }
        if (common_after) {
            p.AccessAfter = host::D3D12_BARRIER_ACCESS_COMMON;
        }
        global_common(p);
        submit_counters.barriers_merged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (b->glob_n == 2) {
        flush_barriers(l);
    }
    b->glob[b->glob_n++] = in;
    b->pending++;
}

static void add_texture(List* l, const host::D3D12_TEXTURE_BARRIER& in) {
    SubmitCounters& s = submit_counters;
    const bool discard = (in.Flags & host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0;
    if (in.LayoutBefore == in.LayoutAfter && !in.SyncBefore && !in.SyncAfter && !discard) {
        s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    BarrierBatch* b = batch_of(l);
    if (b->legacy_textures) {
        flush_barriers(l);   // legacy transitions of textures first, in the title's order
    }
    const uint32_t split = host::D3D12_BARRIER_SYNC_SPLIT;
    if (g_batching && !discard && !((in.SyncBefore | in.SyncAfter) & split)) {
        int k = -1;
        for (int i = (int)b->tex_n - 1; i >= 0; i--) {
            if (b->tex[i].pResource == in.pResource) {
                k = i;
                break;
            }
        }
        if (k >= 0) {
            host::D3D12_TEXTURE_BARRIER& p = b->tex[k];
            if (!memcmp(&p.Subresources, &in.Subresources, sizeof in.Subresources) && p.LayoutAfter == in.LayoutBefore &&
                !(p.Flags & host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD) && !((p.SyncBefore | p.SyncAfter) & split)) {
                if (p.LayoutBefore == in.LayoutAfter && p.SyncBefore == in.SyncAfter && p.AccessBefore == in.AccessAfter &&
                    no_hazard(p.SyncBefore, p.AccessBefore, in.SyncAfter, in.AccessAfter)) {
                    memmove(&b->tex[k], &b->tex[k + 1], (b->tex_n - k - 1) * sizeof b->tex[0]);
                    b->tex_n--;
                    b->pending--;
                    s.barriers_cancelled.fetch_add(2, std::memory_order_relaxed);
                    return;
                }
                p.SyncAfter = in.SyncAfter;          // one barrier: the first's before, the second's after
                p.AccessAfter = in.AccessAfter;
                p.LayoutAfter = in.LayoutAfter;
                s.barriers_merged.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
    if (b->tex_n == 32) {
        flush_barriers(l);
    }
    b->tex[b->tex_n++] = in;
    b->pending++;
}

static void add_legacy(List* l, const host::D3D12_RESOURCE_BARRIER& in) {
    SubmitCounters& s = submit_counters;
    BarrierBatch* b = batch_of(l);
    const bool transition = in.Type == host::D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    if (transition && b->tex_n) {
        flush_barriers(l);   // enhanced texture barriers first, in the title's order
    }
    if (g_batching && in.Flags == host::D3D12_RESOURCE_BARRIER_FLAG_NONE && in.Type != host::D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        host::ID3D12Resource* res = transition ? in.Transition.pResource : in.UAV.pResource;
        for (int i = (int)b->legacy_n - 1; i >= 0; i--) {
            host::D3D12_RESOURCE_BARRIER& p = b->legacy[i];
            const bool touches =
                (p.Type == host::D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && p.Transition.pResource == res) ||
                (p.Type == host::D3D12_RESOURCE_BARRIER_TYPE_UAV && (p.UAV.pResource == res || !p.UAV.pResource || !res)) ||
                (p.Type == host::D3D12_RESOURCE_BARRIER_TYPE_ALIASING &&
                 (p.Aliasing.pResourceBefore == res || p.Aliasing.pResourceAfter == res || !p.Aliasing.pResourceBefore ||
                  !p.Aliasing.pResourceAfter));
            if (!touches) {
                continue;
            }
            if (!transition) {
                if (p.Type == host::D3D12_RESOURCE_BARRIER_TYPE_UAV && p.UAV.pResource == res && !p.Flags) {
                    s.barriers_merged.fetch_add(1, std::memory_order_relaxed);   // the same UAV barrier twice
                    return;
                }
                break;
            }
            if (p.Type != host::D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || p.Flags ||
                p.Transition.Subresource != in.Transition.Subresource || p.Transition.StateAfter != in.Transition.StateBefore) {
                break;
            }
            const uint32_t a = p.Transition.StateBefore, c = in.Transition.StateAfter;
            if (a == c) {
                // A -> B -> A with no host work between: nothing to do when A orders itself (render target, depth
                // write, reads, common); unordered access still needs its UAV barrier.
                if (a == 0 || a == 0x4 || a == 0x10 || !(a & ~kReadStates)) {
                    memmove(&b->legacy[i], &b->legacy[i + 1], (b->legacy_n - i - 1) * sizeof b->legacy[0]);
                    b->legacy_n--;
                    b->pending--;
                    s.barriers_cancelled.fetch_add(2, std::memory_order_relaxed);
                    return;
                }
                if (a == 0x8) {
                    host::ID3D12Resource* r = p.Transition.pResource;
                    p = {};
                    p.Type = host::D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    p.UAV.pResource = r;
                    s.barriers_merged.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                break;
            }
            p.Transition.StateAfter = (host::D3D12_RESOURCE_STATES)c;   // A -> C
            s.barriers_merged.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (b->legacy_n == 32) {
        flush_barriers(l);
    }
    b->legacy[b->legacy_n++] = in;
    b->pending++;
    if (transition) {
        b->legacy_textures = true;
    }
}

// A transition of a range of a pool's buffer: the pool's buffer has no state of its own (it stays in COMMON and every
// use promotes it); what the transition orders is kept, as a buffer barrier with the two states' scopes.
static void pool_transition(List* l, Resource* r, uint32_t before, uint32_t after) {
    SubmitCounters& s = submit_counters;
    if (!(before & ~kReadStates) && !(after & ~kReadStates) && before && after) {
        s.barriers_read_read.fetch_add(1, std::memory_order_relaxed);   // read to read: nothing to order
        return;
    }
    if (g_enhanced == 1) {
        host::D3D12_BUFFER_BARRIER b{};
        uint32_t sync, access;
        state_scope(before, &sync, &access);
        buffer_side_for(l, &sync, &access);
        b.SyncBefore = (host::D3D12_BARRIER_SYNC)sync;
        b.AccessBefore = (host::D3D12_BARRIER_ACCESS)access;
        state_scope(after, &sync, &access);
        buffer_side_for(l, &sync, &access);
        b.SyncAfter = (host::D3D12_BARRIER_SYNC)sync;
        b.AccessAfter = (host::D3D12_BARRIER_ACCESS)access;
        b.pResource = r->h;
        b.Offset = 0;
        b.Size = UINT64_MAX;
        s.barriers_enhanced_from_legacy.fetch_add(1, std::memory_order_relaxed);
        add_buffer(l, b);
        return;
    }
    host::D3D12_RESOURCE_BARRIER u{};
    u.Type = host::D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = r->h;
    add_legacy(l, u);
}


// ---------------------------------------------------------------------------------------------------------------
// Allocators
// ---------------------------------------------------------------------------------------------------------------
static host::D3D12_COMMAND_LIST_TYPE host_list_type(D3D12_COMMAND_LIST_TYPE type) {
    return type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? host::D3D12_COMMAND_LIST_TYPE_COMPUTE
           : type == D3D12_COMMAND_LIST_TYPE_COPY  ? host::D3D12_COMMAND_LIST_TYPE_COPY
           : type == D3D12_COMMAND_LIST_TYPE_BUNDLE ? host::D3D12_COMMAND_LIST_TYPE_BUNDLE
                                                    : host::D3D12_COMMAND_LIST_TYPE_DIRECT;
}

static std::atomic<uint64_t> g_allocator_stamp;
uint64_t allocator_stamp() { return g_allocator_stamp.fetch_add(1, std::memory_order_relaxed) + 1; }

HRESULT allocator_create(D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out) {
    if (!out) {
        return E_INVALIDARG;
    }
    host::ID3D12CommandAllocator* h = nullptr;
    XS_HR(g_host.device->CreateCommandAllocator(host_list_type(type), __uuidof(host::ID3D12CommandAllocator), (void**)&h));
    Allocator* allocator = pool_new<Allocator>();
    object_init(allocator, &allocator_table, K_Allocator);
    allocator->h = h;
    allocator->reset_stamp = allocator_stamp();
    HRESULT hr = allocator->m_pFunction->QueryInterface(allocator, iid, out);
    allocator->m_pFunction->Release(allocator);
    return hr;
}

// The title's allocators are the title's: it resets them when its own fences say the GPU is done with them (the
// console's rule), so nothing of ours waits here. Memory handed out by AllocateFromCommandAllocatorX lives exactly
// as long (the same rule): a reset makes its pages reusable from the first one on.
static bool env_off_early(const wchar_t* name) {
    wchar_t v[8];
    return GetEnvironmentVariableW(name, v, 8) && v[0] == L'0';
}
static uint32_t calls_sum(const List* l) {
    const uint32_t* calls = (const uint32_t*)&l->calls;
    uint32_t sum = 0;
    for (unsigned i = 0; i < sizeof(ListCalls) / 4; i++) {
        sum += calls[i];
    }
    return sum;
}
static HRESULT D3DAPI allocator_reset(ID3D12CommandAllocator* allocator) {
    submit_counters.title_allocator_resets.fetch_add(1, std::memory_order_relaxed);
    Allocator* a = static_cast<Allocator*>(allocator);
    static const bool close_first = !env_off_early(L"XL_LIST_CLOSE_ON_RESET");   // 0: the old behaviour (control)
    if (List* l = a->recording; close_first && l && l->open && l->allocator == a) {
        // The title resets the allocator while a list it gave that allocator is still open: the title is done with that
        // recording (it reuses the memory under it). The host refuses the reset then (#543), so the host list is
        // closed first; it stays closed until the title's next Reset of it (calls before that are counted).
        l->closed_by_us = true;
        l->open = false;
        l->forced_calls = calls_sum(l);
        if (l->batch) {
            l->batch->pending = l->batch->legacy_n = l->batch->tex_n = l->batch->buf_n = l->batch->glob_n = 0;
        }
        const HRESULT closed = l->h->Close();
        if (SUCCEEDED(closed)) {
            l->host_open = false;
        }
        if (submit_counters.allocator_reset_under_list.fetch_add(1, std::memory_order_relaxed) < 8) {
            xl::log("d3d12_xs: the title resets allocator %p while its list %p (host %p, type %d, %u calls recorded, "
                    "executed %u times) is still open: the host list is closed first (%#lx)",
                    a, l, l->h, (int)l->m_Type, l->forced_calls, l->executions, closed);
        }
    }
    a->recording = nullptr;
    a->current = a->pages;
    a->used = 0;
    const HRESULT hr = a->h->Reset();
    if (SUCCEEDED(hr)) {
        a->reset_stamp = allocator_stamp();   // every recording made in it before is gone on the host (List::host_stamp)
        ring_allocator_reset(a);
        home::release_global(a);
    }
    return hr;
}
static void D3DAPI allocator_callback(ID3D12CommandAllocator*, D3D12XBOX_COMMAND_ALLOCATOR_CALLBACK, UINT64) {}

// ---------------------------------------------------------------------------------------------------------------
// AllocateFromCommandAllocatorX: memory with the lifetime of the list's allocator, written by the CPU, read by the
// GPU at the same address (the title binds the pointer as a GPU virtual address: root views, views, indirect
// arguments). Here: bump allocation in pages of the upload blocks of xs::vram (CPU write-combined, a region of the
// address map each, so the pointer IS the title's GPU address with no translation of ours). No host object per call
// and no lock: an allocator records into one list at a time (the D3D12 rule), so its pages and bump offset are that
// thread's. vram's lock is taken only when an allocator needs a page it has never had (its high-water mark grows).
// Pages are 64 KiB (larger requests get a page of their own size); they stay with the allocator across resets and go
// back to the blocks when it ends. An allocator may hold at most kAllocatorCap; beyond, and when no upload block can
// be made, the call returns null as the console's does when memory is unavailable (counted, said).
// ---------------------------------------------------------------------------------------------------------------
static const uint64_t kAllocatorPage = 64ull << 10;
static const uint64_t kAllocatorCap = 256ull << 20;
static std::atomic<uint64_t> g_cmdmem_calls, g_cmdmem_bytes, g_cmdmem_pages, g_cmdmem_page_bytes, g_cmdmem_held,
    g_cmdmem_null, g_cmdmem_bad_alignment;

static void* D3DAPI allocate_from_allocator(ID3D12GraphicsCommandList8* list, UINT size, UINT alignment) {
    List* l = static_cast<List*>(static_cast<ID3D12GraphicsCommandList*>(list));
    Allocator* a = l->allocator;
    l->calls.other++;
    g_cmdmem_calls.fetch_add(1, std::memory_order_relaxed);
    if (!alignment) {
        alignment = 1;
    }
    if (!a || (alignment & (alignment - 1)) || alignment > kAllocatorPage) {
        g_cmdmem_bad_alignment.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const uint64_t want = size ? size : 1;
    // The pages after `current` were made before the last reset: walk them first (in order: what a recording asks
    // for in the same order fits the same pages again).
    AllocatorPage* p = a->current ? a->current : a->pages;
    uint64_t used = a->current ? a->used : 0;
    for (; p; p = p->next, used = 0) {
        const uint64_t at = (((uint64_t)(uintptr_t)p->cpu + used + alignment - 1) & ~(uint64_t)(alignment - 1)) -
                            (uint64_t)(uintptr_t)p->cpu;
        if (at + want <= p->bytes) {
            a->current = p;
            a->used = at + want;
            g_cmdmem_bytes.fetch_add(want, std::memory_order_relaxed);
            return p->cpu + at;
        }
        if (!p->next) {
            break;
        }
    }
    // A new page at the end of the chain. Its block is 64 KiB aligned in the host's address space (heap placement),
    // so any alignment up to a page holds at its start.
    const uint64_t bytes = want <= kAllocatorPage ? kAllocatorPage : (want + kAllocatorPage - 1) & ~(kAllocatorPage - 1);
    if (a->held + bytes > kAllocatorCap) {
        if (g_cmdmem_null.fetch_add(1) < 4) {
            xl::log("d3d12_xs: AllocateFromCommandAllocatorX(%u, %u): the allocator already holds %.1f MiB (cap %.0f MiB): "
                    "null, as the console answers when memory is unavailable",
                    size, alignment, a->held / 1048576.0, kAllocatorCap / 1048576.0);
        }
        return nullptr;
    }
    vram::Place place;
    host::ID3D12Heap* heap = nullptr;
    uint64_t offset = 0;
    host::ID3D12Resource* buffer = nullptr;
    void* mapped = nullptr;
    uint32_t region = 0;
    if (FAILED(vram::place(vram::UPLOAD, bytes, kAllocatorPage, &place, &heap, &offset))) {
        if (g_cmdmem_null.fetch_add(1) < 4) {
            xl::log("d3d12_xs: AllocateFromCommandAllocatorX(%u, %u): no upload block for a page of %.0f KiB: null", size,
                    alignment, bytes / 1024.0);
        }
        return nullptr;
    }
    vram::block_buffer(place, &buffer, &mapped, &region);
    AllocatorPage* page = pool_new<AllocatorPage>();
    page->next = nullptr;
    page->cpu = (uint8_t*)mapped;
    page->bytes = bytes;
    page->place = place;
    if (p) {
        p->next = page;
    } else {
        a->pages = page;
    }
    a->held += bytes;
    a->current = page;
    a->used = want;
    g_cmdmem_pages.fetch_add(1, std::memory_order_relaxed);
    g_cmdmem_page_bytes.fetch_add(bytes, std::memory_order_relaxed);
    g_cmdmem_held.fetch_add(bytes, std::memory_order_relaxed);
    g_cmdmem_bytes.fetch_add(want, std::memory_order_relaxed);
    static std::atomic<long> said;
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
        xl::log("d3d12_xs: AllocateFromCommandAllocatorX: allocator %p takes a page of %.0f KiB at %p (upload block %u, "
                "region %u: the pointer is the title's GPU address)",
                a, bytes / 1024.0, mapped, (unsigned)place.block, region);
    }
    return page->cpu;
}

void allocator_memory_free(Allocator* a) {
    a->reset_stamp = allocator_stamp();   // (the allocator ends: no recording of it may be executed any more)
    ring_allocator_reset(a);
    home::release_global(a);
    for (AllocatorPage* p = a->pages; p;) {
        AllocatorPage* next = p->next;
        vram::release(p->place);
        g_cmdmem_held.fetch_sub(p->bytes, std::memory_order_relaxed);
        pool_delete(p);
        p = next;
    }
    a->pages = a->current = nullptr;
    a->used = a->held = 0;
}

void allocator_memory_log() {
    xl::log("d3d12_xs AllocateFromCommandAllocatorX: %llu calls, %.1f MiB handed out; pages made %llu (%.1f MiB), held "
            "now %.1f MiB; null answers %llu (cap or no block), bad alignments %llu",
            g_cmdmem_calls.load(), g_cmdmem_bytes.load() / 1048576.0, g_cmdmem_pages.load(),
            g_cmdmem_page_bytes.load() / 1048576.0, g_cmdmem_held.load() / 1048576.0, g_cmdmem_null.load(),
            g_cmdmem_bad_alignment.load());
}

// ---------------------------------------------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------------------------------------------
static void list_pipeline_state(List* l, Pipeline* p, uint8_t use) {
    Pipeline* base = p->base ? p->base : p;
    l->needs_global[p->compute != 0] = use == kRun && base->global_window;
    const uint8_t side_bit = uint8_t(p->compute ? 2u : 1u);   // heap windows: prefer the identity window (xs_windows.cpp)
    l->heap_indexing = uint8_t((l->heap_indexing & ~side_bit) | (use == kRun && base->heap_index ? side_bit : 0));
    if (l->windowed && use == kRun && base->heap_index && l->window != l->view_heap->window_identity)
        l->win->side[p->compute != 0].check = true;   // (move to the identity window if it shows the tables)
    const uint16_t block = use == kRun ? base->sampler_block : 0;
    if (block) use = kSkipSamplerHeap;
    l->root_memo[p->compute != 0] = 0;   // (root views: the new pipeline is checked against the placeholders)
    l->far_need[p->compute != 0] = use == kRun ? base->root_far_routed : 0;   // (rootfar2)
    if (p->compute) {
        l->compute = use;
        l->compute_pipeline = p;
        l->need_block_compute = block;
    } else {
        l->graphics = use;
        l->graphics_pipeline = base;
        l->need_block_graphics = block;
    }
}

HRESULT list_create(const D3D12XBOX_COMMAND_LIST_DESC* desc, ID3D12CommandAllocator* allocator,
                    ID3D12PipelineState* initial, REFIID iid, void** out) {
    if (!desc || !allocator || !out) {
        return E_INVALIDARG;
    }
    if (desc->Type == D3D12XBOX_COMMAND_LIST_TYPE_DMA) {
        xl::log("TODO d3d12_xs: CreateCommandListX for a DMA list (the console's copy engine)");
        return E_NOTIMPL;
    }
    host::ID3D12GraphicsCommandList7* h = nullptr;
    host::ID3D12PipelineState* initial_host = nullptr;
    const uint8_t initial_use = initial ? pipeline_use(static_cast<Pipeline*>(initial), &initial_host) : kSkipStandin;
    XS_HR(g_host.device->CreateCommandList(0, host_list_type(desc->Type), static_cast<Allocator*>(allocator)->h,
                                           initial_host, __uuidof(host::ID3D12GraphicsCommandList7), (void**)&h));
    barriers_start();
    List* list = pool_new<List>();
    list->graphics = list->compute = kSkipStandin;
    list->timing_slot = ~0u;
    list->work_at_sync = ~0u;   // unknown work before the list's start (see list_reset)
    if (initial) list_pipeline_state(list, static_cast<Pipeline*>(initial), initial_use);
    object_init(list, &list_table, K_List);
    list->h = h;
    list->shadow.pso = initial_host;   // (the rest of the shadow is zero: nothing set)
    list->m_Type = desc->Type;
    list->allocator = static_cast<Allocator*>(allocator);
    list->allocator->recording = list;
    list->open = true;
    list->host_open = true;   // (the host makes a list recording)
    list->host_allocator = list->allocator;
    list->host_stamp = list->allocator->reset_stamp;
    recording_begun(list);   // a list is made recording
    if (g_gpu_timing) {
        timing_list_begin(list);
    }
    // The put pointer and every limit stay null (the pool hands out zeroed records): "pPut < limit" is false for
    // each inline method of the header, which then calls our table.
    static std::atomic<long> said;
    if (said.fetch_add(1) < 4) {
        xl::log("d3d12_xs: command list %p (type %d, flags %#x, barrier batch %u) records into host list %p", list,
                (int)desc->Type, (unsigned)desc->Flags, desc->ResourceBarrierBatchSize, h);
    }
    HRESULT hr = list->m_pFunction->QueryInterface(list, iid, out);
    list->m_pFunction->Release(list);
    return hr;
}

// Recordings no queue has been given yet (xs.h). The counters say how late the title submits what it records: the
// frames' rule (frame_retired, one frame of margin) covers a recording given to a queue in the frame it was begun in
// or the next one; later ones are counted and said (deferred host textures may be reused
// under them).
std::atomic<long> g_recordings_pending;
static std::atomic<uint64_t> g_recordings_given, g_recordings_next_frame, g_recordings_late, g_recordings_latest,
    g_recordings_left_out, g_recordings_ended_unused;
void recording_begun(List* list) {
    if (!list->pending) {
        list->pending = true;
        g_recordings_pending.fetch_add(1, std::memory_order_acq_rel);
    }
    list->reset_frame = counters.frames.load(std::memory_order_relaxed);
}
void recording_given(List* list, bool to_host) {
    if (!list->pending) {
        return;   // executed again without a Reset: counted where it is executed
    }
    if (to_host) {
        const uint64_t age = counters.frames.load(std::memory_order_relaxed) - list->reset_frame;
        g_recordings_given.fetch_add(1, std::memory_order_relaxed);
        if (age == 1) {
            g_recordings_next_frame.fetch_add(1, std::memory_order_relaxed);
        } else if (age > 1) {
            uint64_t most = g_recordings_latest.load(std::memory_order_relaxed);
            while (age > most && !g_recordings_latest.compare_exchange_weak(most, age)) {
            }
            if (g_recordings_late.fetch_add(1, std::memory_order_relaxed) < 4) {
                xl::log("TODO d3d12_xs: list %p is given to a queue %llu frames after its Reset: what it bound is covered "
                        "for one frame only (deferred host textures)", list, age);
            }
        }
    } else {
        g_recordings_left_out.fetch_add(1, std::memory_order_relaxed);
    }
    list->pending = false;
    g_recordings_pending.fetch_sub(1, std::memory_order_acq_rel);
}
void recording_gone(List* list) {
    if (list->pending) {
        list->pending = false;
        g_recordings_ended_unused.fetch_add(1, std::memory_order_relaxed);
        g_recordings_pending.fetch_sub(1, std::memory_order_acq_rel);
    }
}
void recordings_log() {
    xl::log("d3d12_xs recordings: given to a queue %llu (in the frame after their Reset %llu, later %llu, latest %llu "
            "frames), left out for good %llu, lists ended with a recording never executed %llu; not given to a queue now %ld",
            g_recordings_given.load(), g_recordings_next_frame.load(), g_recordings_late.load(), g_recordings_latest.load(),
            g_recordings_left_out.load(), g_recordings_ended_unused.load(), g_recordings_pending.load());
}

// The descriptor class of a volatile direct view can change between recording
// and submission. Keep one set of masks per touched heap/table word. The ring
// has its own immutable copy. Nothing visits untouched descriptors.
// One block holds 512 words; a recording that touches more chains further blocks (imgfix: the world's compute lists
// with 700 to 1,400 small dispatches, each on its own table, ran out of one block and lost every later dispatch to
// "recording has too many volatile typed view words": 450,000 commands in a four-minute world run of main 94).
// Ownership: the blocks belong to the list. List Reset empties them and keeps them for the next recording (no
// allocation per frame once a list has reached its size); list_forget returns them all to the pool. Blocks fill in
// order: every block before the first one with room is full, every block after it is empty (an empty block ends the
// walks of Reset and of the execution check). A recording beyond MaxBlocks (bounded memory per list) and a pool
// without memory each refuse the command by its own name. Same threading as the one-block table: written by the
// recording thread, read at ExecuteCommandLists of the closed list.
struct TypedChecks {
    static constexpr uint32_t Capacity = 512;     // words per block
    static constexpr uint32_t MaxBlocks = 64;     // 32,768 words per recording
    struct Word {
        const DescriptorHeap* heap;
        uint64_t floats, uints, program, packed, plain, no_unorm, packed8;   // packed8: 8-bit UNORM selected (vol32)
        uint32_t first;
        uint16_t exact;  // one-based index, allocated only for exact Texture2D proofs
    };
    struct ExactWords {
        struct Word { uint64_t packed_atomics, r32_srvs, r32_uavs; };
        static constexpr uint32_t Capacity = 128;
        Word words[Capacity];
    };
    Word words[Capacity];
    uint16_t hashes[2 * Capacity];   // index + 1; zero is empty
    uint32_t count;
    TypedChecks* next;               // the recording's further blocks
    // Exact Texture2D view proofs (descproof): one pooled block of ExactWords per recording, held by the FIRST block
    // only (Word::exact of a word in any block indexes it); null and zero in every further block.
    ExactWords* exact{};
    uint16_t exact_count{};
    uint16_t& slot(const DescriptorHeap* heap, uint32_t first) {
        const uint32_t hash = uint32_t((uintptr_t)heap >> 4) ^ (first * 0x9e3779b1u);
        for (uint32_t i = hash ^ (hash >> 16);; ++i) {
            auto& at = hashes[i & (_countof(hashes) - 1)];
            if (!at || (words[at - 1].heap == heap && words[at - 1].first == first)) return at;
        }
    }
};
static std::atomic<uint64_t> g_typed_check_blocks, g_typed_rewrites, g_exact_texture_lists;   // (blocks: alive, all lists)

// Room for `words` more words in the list's blocks, chaining new ones. Counted as if none of the words were there yet
// (as the one-block check did), so the adds that follow cannot fail. Walks the full blocks and the first one with room
// (one block in the common case, as before); a refused command leaves nothing in the table.
enum class TypedRoom { Ok, Full, NoMemory };
static TypedRoom typed_checks_reserve(TypedChecks*& head, uint32_t words) {
    if (!head) {
        head = pool_new<TypedChecks>();
        if (!head) return TypedRoom::NoMemory;
        ++g_typed_check_blocks;
    }
    TypedChecks* b = head;
    for (uint32_t room = TypedChecks::Capacity - b->count, blocks = 1; room < words; ++blocks) {
        if (!b->next) {
            if (blocks >= TypedChecks::MaxBlocks) return TypedRoom::Full;
            b->next = pool_new<TypedChecks>();
            if (!b->next) return TypedRoom::NoMemory;
            ++g_typed_check_blocks;
        }
        b = b->next;
        room += TypedChecks::Capacity - b->count;
    }
    return TypedRoom::Ok;
}
// The word of (heap, first) in the list's blocks, added to the first block with room when it is not there. One hash
// probe per full block and one in the block with room (the common case: one probe, as before).
static TypedChecks::Word& typed_checks_word(TypedChecks* b, const DescriptorHeap* heap, uint32_t first, uint64_t program) {
    for (; b->count == TypedChecks::Capacity; b = b->next) {   // (typed_checks_reserve made a block with room)
        const uint16_t at = b->slot(heap, first);
        if (at) return b->words[at - 1];
    }
    uint16_t& at = b->slot(heap, first);
    if (!at) {
        b->words[b->count] = {heap, 0, 0, program, 0, 0, 0, 0, first, 0};
        at = uint16_t(++b->count);
    }
    return b->words[at - 1];
}

// Keep short recordings inline. Large recordings index the exact checks they
// use in a pooled block so repeated bindings do not scan the accumulated list.
// The bits a d16 entry's view must prove (List::D16Check::need).
static uint32_t d16_need_bits(uint32_t need) { return need == 1 ? 8u : need == 2 ? 32u : 16u; }
struct D16Checks {
    static constexpr uint32_t Capacity = 256;
    List::D16Check entries[Capacity];
    uint16_t hashes[2 * Capacity];
    uint16_t& slot(const List::D16Check& check) {
        const uint32_t hash = uint32_t(uintptr_t(check.heap) >> 4) ^
                              (check.entry * 0x9e3779b1u) ^ check.need;
        for (uint32_t i = hash ^ (hash >> 16);; ++i) {
            auto& at = hashes[i & (_countof(hashes) - 1)];
            if (!at) return at;
            const auto& prior = entries[at - 1];
            if (prior.heap == check.heap && prior.entry == check.entry && prior.need == check.need) return at;
        }
    }
    void add(uint32_t index, const List::D16Check& check) {
        slot(check) = uint16_t(index + 1);
        entries[index] = check;
    }
};
static std::atomic<uint64_t> g_d16_overflow_lists, g_d16_overflow_recordings;

void list_forget(List* list) {
    list_cut_free(list);   // the extra host lists of cuts (List::h is the list's own again)
    ring_release(list);
    recording_gone(list);
    sync_list_forget(list);
    if (list->typed_checks) {
        if (list->typed_checks->exact) {   // (first block only)
            pool_delete(list->typed_checks->exact);
            --g_exact_texture_lists;
        }
        for (TypedChecks* b = list->typed_checks; b;) {
            TypedChecks* next = b->next;
            pool_delete(b);
            --g_typed_check_blocks;
            b = next;
        }
        list->typed_checks = nullptr;
    }
    if (list->d16_overflow) {
        pool_delete(list->d16_overflow);
        list->d16_overflow = nullptr;
        --g_d16_overflow_lists;
    }
    delete (std::vector<JournalOp>*)list->dred_journal;   // (XL_D3D_DRED only)
    list->dred_journal = nullptr;
    delete list->dred_roots;
    list->dred_roots = nullptr;
    free(list->far_check);   // (rootfar2, XL_ROOT_FAR_CHECK=1 only)
    list->far_check = nullptr;
    list->far_check_n = 0;
    if (list->win) {
        windows_close(list);
        pool_delete(list->win);
        list->win = nullptr;
    }
    list->windowed = false;
    if (list->batch) {
        pool_delete(list->batch);
        list->batch = nullptr;
    }
}

static D3D12_COMMAND_LIST_TYPE D3DAPI list_type(ID3D12CommandList* list) { return list->m_Type; }

static HRESULT D3DAPI list_close(ID3D12GraphicsCommandList* list) {
    List* l = L(list);
    if (l->cut_pending) {   // no work after the wait: no cut, the wait goes after the list (its tail)
        l->cut_pending = false;
        list_cut_settle(l);
    }
    if (l->closed_by_us) {
        // Closed on the host when the title reset the allocator under it: nothing more reached the host list.
        if (calls_sum(l) != l->forced_calls) {
            submit_counters.calls_after_forced_close.fetch_add(calls_sum(l) - l->forced_calls, std::memory_order_relaxed);
        }
        l->calls = {};
        return S_OK;
    }
    if (l->allocator && l->allocator->recording == l) {
        l->allocator->recording = nullptr;
    }
    if (l->batch && l->batch->pending) {
        flush_barriers(l);   // barriers at the end of a list order against the next list's work
    }
    if (g_gpu_timing && l->timing_slot != ~0u) {
        timing_list_end(l);
    }
    if (g_dred_markers) {
        journal_close(l);
    }
    if (l->win) windows_close(l);   // heap windows: this recording's counts
    HRESULT hr = l->h->Close();
    l->open = false;
    if (SUCCEEDED(hr)) {
        l->host_open = false;
    }
    if (FAILED(hr)) {
        l->close_failed = true;
        if (submit_counters.close_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
            xl::log("d3d12_xs: Close of list %p (host %p, type %d) failed: %#lx (the host keeps it in an error state)", l,
                    l->h, (int)l->m_Type, hr);
        }
        host_device_check("Close");
    }
    if (l->executions) {   // closed again after executions without a Reset between (the console's async execution?)
        static std::atomic<long> said;
        if (said.fetch_add(1) < 8) {
            xl::log("d3d12_xs: list %p (host %p) closed again after %u executions without a Reset; this recording: host "
                    "work %u, calls %u", l, l->h, l->executions, l->host_work, calls_sum(l));
        }
    }
    l->recorded = l->calls;
    // Nothing for the host's GPU in this recording (its memory values, if any, are ours: xs_sync.cpp does them): its
    // executions give the host nothing (xs_sync.cpp execute_host). XL_EMPTY_LISTS=1: given all the same (a control).
    static const bool leave_out_empty = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_EMPTY_LISTS", v, 8) && v[0] == L'1');
    }();
    l->host_empty = leave_out_empty && !l->host_work && !l->barriers_out && l->timing_slot == ~0u;
    if (!l->host_work && !l->barriers_out) {
        recording_given(l, false);   // closed with nothing for the host: it names no host object (not pending)
    }
    // The calls of this recording join the totals: one pass over a dozen integers per list, not per call.
    const uint32_t* calls = (const uint32_t*)&l->calls;
    for (unsigned i = 0; i < sizeof(ListCalls) / 4; i++) {
        if (calls[i]) {
            counters.total[i].fetch_add(calls[i], std::memory_order_relaxed);
            counters.frame[i].fetch_add(calls[i], std::memory_order_relaxed);
        }
    }
    l->calls = {};
    return hr;
}

// The threads that record lists (parallel recording): a set of at most 32, filled once per thread.
static std::atomic<uint32_t> g_record_threads[32];
static void recording_thread_seen(uint32_t thread) {
    for (auto& t : g_record_threads) {
        uint32_t have = t.load(std::memory_order_relaxed);
        if (!have && t.compare_exchange_strong(have, thread)) {
            submit_counters.recording_threads_seen.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (have == thread) {
            return;
        }
    }
}

static HRESULT D3DAPI list_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                 ID3D12PipelineState* initial) {
    List* l = L(list);
    if (l->allocator && l->allocator->recording == l) {
        // (an open list: the host refuses its Reset, said by its debug layer; a closed one: the allocator it recorded
        // with must not take it for its open recording any more, allocator_reset)
        l->allocator->recording = nullptr;
    }
    // The previous recording's bind-ring records leave the allocator they were made with BEFORE the list counts as
    // reset: until then a Reset of that allocator on another thread (ring_allocator_reset, under its lock) takes the
    // list for one of its own and marks it closed by us. Marked after `closed_by_us = false` below (the order before
    // 2026-12-01), the new recording was taken for a dead one: its Close skipped the host's, its execution was left out,
    // and the next Reset of the still open host list failed (world16: one such list, 3 s before the title's breakpoint).
    // Test switches (xstest --ring check 7): XL_TEST_RESET_RACE=1 resets the previous allocator's records here, as the
    // other thread did, at the worst moment; XL_LIST_RESET_RING_LATE=1 restores the old order (the control).
    static const bool ring_late = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_LIST_RESET_RING_LATE", v, 4) == 1 && v[0] == L'1';
    }();
    static const bool race_test = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_RESET_RACE", v, 4) == 1 && v[0] == L'1';
    }();
    Allocator* const previous = l->allocator;
    if (!ring_late) {
        ring_release(l);
    }
    l->allocator = static_cast<Allocator*>(allocator);
    l->allocator->recording = l;
    // (allocator_reset on another thread takes the list as open on ITS allocator only if it reads open == true; the
    // new allocator is stored first)
    std::atomic_thread_fence(std::memory_order_release);
    l->open = true;
    l->closed_by_us = false;
    if (race_test && previous && previous != l->allocator) {
        ring_allocator_reset(previous);
    }
    l->last_region = nullptr;
    l->graphics = l->compute = kSkipStandin;   // nothing set yet
    l->index_unbacked = l->rect = l->vertex_unbacked = l->root_zero_graphics = l->root_zero_compute = false;
    l->root_placeholders[0] = l->root_placeholders[1] = 0;
    l->root_memo[0] = l->root_memo[1] = 0;
    l->far_need[0] = l->far_need[1] = l->far_bound[0] = l->far_bound[1] = l->far_ever[0] = l->far_ever[1] = 0;   // (rootfar2)
    l->far_check_n = 0;
    l->global_version[0] = l->global_version[1] = 0;
    l->needs_global[0] = l->needs_global[1] = false;
    // The recording before cannot be executed again: its raw-window table headers go behind their readers.
    if (l->raw_epoch) raw_window::recording_reset(l);
    l->recorded_global = false;
    l->root_graphics = l->root_compute = nullptr;
    l->alias_params = 0;
    l->failed_tables[0] = l->failed_tables[1] = 0;
    l->compute_view_tables_bound = 0;
    l->graphics_view_tables_bound = 0;
    if (l->typed_checks) l->typed_checks->exact_count = 0;   // (the exact block is kept for the next recording)
    for (TypedChecks* b = l->typed_checks; b && b->count; b = b->next) {   // (blocks fill in order: an empty one ends them)
        b->count = 0;
        memset(b->hashes, 0, sizeof b->hashes);
    }
    l->typed_refused_at_submit = false;
    l->gpu_left_out = false;
    // eitaint: a new recording's taint (the arrays are read only below their counts)
    l->ei.n = l->ei.broad = l->ei.broads = l->ei.ran = l->ei.reads = 0;
    l->ei.unknown = 0;
    l->ei.narrow_lost = l->ei.ran_lost = false;
    l->ei_refused_at_submit = false;
    memset(l->taint_entry, 0, sizeof l->taint_entry);
    memset(l->taint_root_uav, 0, sizeof l->taint_root_uav);
    if (l->d16_overflow && l->d16_checks) memset(l->d16_overflow->hashes, 0, sizeof l->d16_overflow->hashes);
    l->d16_checks = 0;   // a new recording
    l->sampler_heap = nullptr;
    l->view_heap = nullptr;
    l->windowed = false;   // (heap windows: the shadow is made anew at the next SetDescriptorHeaps)
    l->heap_indexing = 0;
    l->block_graphics = l->block_compute = 0;
    l->need_block_graphics = l->need_block_compute = 0;
    if (g_dred_markers) {
        journal_close(l);   // (a reset without a close: what was recorded is kept under the host list all the same)
    }
    l->dred_record = 0;
    if (l->dred_roots)
        *l->dred_roots = {};
    memset(l->dred_tables, 0, sizeof l->dred_tables);
    l->graphics_pipeline = l->compute_pipeline = nullptr;
    host::ID3D12PipelineState* h = nullptr;
    if (initial) {
        uint8_t use = pipeline_use(static_cast<Pipeline*>(initial), &h);
        list_pipeline_state(l, static_cast<Pipeline*>(initial), use);
    }
    if (l->sync_first) {
        sync_list_reset(l);   // the memory values recorded last time (xs_sync.cpp)
    }
    if (l->batch) {
        l->batch->pending = l->batch->legacy_n = l->batch->tex_n = l->batch->buf_n = l->batch->glob_n = 0;
        l->batch->legacy_textures = false;
    }
    // Earlier lists of the same submission may have written what a SyncX first in this list orders: unknown work before.
    l->host_work = 0;
    l->work_at_sync = ~0u;
    l->timing_slot = ~0u;
    l->executions = 0;
    l->close_failed = false;
    l->barriers_out = false;
    l->host_empty = false;
    recording_begun(l);
    list_cut_reset(l);    // a recording cut last time records into the list's own host list again (xs_cut.cpp)
    shadow_reset(l, h);
    XS_LIST_NOTE(l->h, "reset", nullptr, nullptr, l->m_Type);
    submit_counters.list_resets.fetch_add(1, std::memory_order_relaxed);
    const uint32_t thread = GetCurrentThreadId();
    if (thread != l->record_thread) {
        l->record_thread = thread;
        recording_thread_seen(thread);
    }
    // (A host list may be reset and recorded again while its previous execution still runs: the host allows it, as the
    // console does. Only the same recording executed twice at once is forbidden; see xs_queue.cpp execute_unusual.)
    HRESULT hr = l->h->Reset(l->allocator->h, h);
    if (SUCCEEDED(hr)) {
        // The host list records into this allocator's memory from here on (the generation is read after the host's
        // call: a Reset of the allocator before it belongs to the time before this recording).
        l->host_open = true;
        l->host_allocator = l->allocator;
        l->host_stamp = l->allocator->reset_stamp;
    } else if (submit_counters.list_reset_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
        // The host list keeps its state (open or closed) and its previous recording; what the title records now does
        // not reach a recording of its own (execute looks at host_open and host_stamp).
        xl::log("d3d12_xs: the host's Reset of list %p (host %p, type %d) with allocator %p failed: %#lx; the host list "
                "is %s, its recording in allocator %p; executions since the last Reset that worked: %u; frame %llu",
                l, l->h, (int)l->m_Type, l->allocator, hr, l->host_open ? "still OPEN" : "closed", l->host_allocator,
                l->executions, (unsigned long long)counters.frames.load());
    }
    if (ring_late && SUCCEEDED(hr)) {
        ring_release(l);
    }
    if (g_gpu_timing && SUCCEEDED(hr)) {
        timing_list_begin(l);
    }
    return hr;
}

static void D3DAPI list_clear_state(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) {
    List* l = L(list);
    host::ID3D12PipelineState* h = nullptr;
    l->graphics = l->compute = kSkipStandin;
    l->graphics_pipeline = l->compute_pipeline = nullptr;
    l->needs_global[0] = l->needs_global[1] = false;
    l->block_graphics = l->block_compute = l->need_block_graphics = l->need_block_compute = 0;
    l->root_graphics = l->root_compute = nullptr;
    l->alias_params = 0;
    l->failed_tables[0] = l->failed_tables[1] = 0;
    l->root_placeholders[0] = l->root_placeholders[1] = 0;
    l->root_memo[0] = l->root_memo[1] = 0;
    l->far_need[0] = l->far_need[1] = l->far_bound[0] = l->far_bound[1] = l->far_ever[0] = l->far_ever[1] = 0;   // (rootfar2)
    l->far_check_n = 0;
    l->root_zero_graphics = l->root_zero_compute = false;
    l->compute_view_tables_bound = 0;
    l->graphics_view_tables_bound = 0;
    l->sampler_heap = l->view_heap = nullptr;
    l->windowed = false;
    l->heap_indexing = 0;
    if (pipeline) {
        uint8_t use = pipeline_use(static_cast<Pipeline*>(pipeline), &h);
        list_pipeline_state(l, static_cast<Pipeline*>(pipeline), use);
    }
    l->global_version[0] = l->global_version[1] = 0;
    l->root_graphics = l->root_compute = nullptr;
    l->alias_params = 0;
    l->failed_tables[0] = l->failed_tables[1] = 0;
    l->h->ClearState(h);
    shadow_reset(l, h);   // (the host's state as at its creation, with this pipeline)
}

static uint16_t list_skip_verdict(uint8_t state, uint16_t pipeline_verdict) {
    return state == kSkipSamplerHeap ? sampler_heap_missing_verdict() : pipeline_verdict;
}

// ---- eitaint: ExecuteIndirect records of left-out producers (README "ExecuteIndirect records of left-out producers") ----
// The layer leaves single dispatches and draws out (stand-in or pending pipelines, tables it cannot bind, raw-alias,
// typed, d16 and extent gates). A refusal did not follow the data: when the program left out writes the record an
// ExecuteIndirect later reads its arguments from, the indirect command ran on bytes the console's producer would have
// written (eiroot: 7ddd8310 left out, b7d3fdc27846c8ae dispatched garbage group counts, the async queue starved). Now
// every leave-out of a dispatch or draw (the guard below: whatever path returns before the host call) adds the title
// ranges of the buffer UAVs its program writes (Pipeline::taint; the entry's range, xs_device.cpp uav_range_at; a root
// UAV: its address to the end of its region) to the recording's taint, or, when they cannot be told, an "unknown"
// reason. Narrow ranges (views of <= 64 KiB) and the exact ranges of left-out copies (key kCopyKey) take the <= 16
// slots; broad ones (pool-wide views) are only counted (audit M1). An ExecuteIndirect (dispatch or draw) whose argument
// or count range intersects a narrow taint is left out by name ("ExecuteIndirect record's producer was left out"), as
// is every ExecuteIndirect after a narrow taint did not fit. A taint is cleared when the same program (key) runs later
// in the recording on a narrow view that covers it (audit M4, S2). R1b, across lists of a queue: xs_queue.cpp execute
// calls ei_queue_submit (below). XL_EI_TAINT=count: everything counted and logged, nothing left out; 0: off; enforce
// (default): narrow hits left out; strict: also every ExecuteIndirect after an unknown or broad taint, and every list
// with ExecuteIndirects on a queue whose set lost a taint or took an unknown one. Cost: per dispatch and draw that
// reaches the host and writes buffer UAVs, the ranges of its writes (uav_range_at); per left-out one a few stores; per
// ExecuteIndirect one compare of the counts, and a sorted insert of what it read.
enum : uint8_t { kTaintNoReflection = 1, kTaintHeap = 2, kTaintEntry = 4, kTaintRoot = 8, kTaintReasons = 4 };
static const char* const kTaintReasonNames[kTaintReasons] = {
    "no reflection (pending, or never translated)", "a write through the resource heap or past 6 bindings",
    "a table entry without a known buffer UAV range (or parameter past 15)", "a root UAV outside the title's memory"};
// XL_EI_TAINT_MUTATE (a test's control only: xstest --ring case 10, build.cmd): the rule before an audit fix of eitaint
// comes back, so that the case proving the fix must fail. shared (M1: broad taints take narrow slots), reads (M2: reads
// past 16 are dropped), whole (M3: a list R1b leaves out whole leaves no taints), key (M4: one taint per range, the last
// writer's key), copy (S5: left-out copies taint nothing).
enum : uint8_t { kMutateNone, kMutateShared, kMutateReads, kMutateWhole, kMutateKey, kMutateCopy };
static const uint8_t g_ei_mutate = [] {
    wchar_t v[16] = L"";
    if (!GetEnvironmentVariableW(L"XL_EI_TAINT_MUTATE", v, 16)) return kMutateNone;
    return !wcscmp(v, L"shared") ? kMutateShared : !wcscmp(v, L"reads") ? kMutateReads : !wcscmp(v, L"whole") ? kMutateWhole :
           !wcscmp(v, L"key") ? kMutateKey : !wcscmp(v, L"copy") ? kMutateCopy : kMutateNone;
}();
uint8_t ei_taint_mode() {
    static const uint8_t mode = [] {
        wchar_t v[16] = L"";
        uint8_t m = 2;
        // XL_EI_TAINT: enforce (default) leaves out ExecuteIndirects reading a left-out producer's range; count; strict; 0
        if (GetEnvironmentVariableW(L"XL_EI_TAINT", v, 16))
            m = !wcscmp(v, L"0") ? 0 : !wcscmp(v, L"count") ? 1 : !wcscmp(v, L"strict") ? 3 : 2;
        static const char* const names[4] = {"0 (off)", "count (nothing left out)", "enforce", "strict (unknown taints too)"};
        static const char* const mutations[6] = {"", " (XL_EI_TAINT_MUTATE=shared: a test's control)",
                                                 " (XL_EI_TAINT_MUTATE=reads: a test's control)", " (XL_EI_TAINT_MUTATE=whole: a test's control)",
                                                 " (XL_EI_TAINT_MUTATE=key: a test's control)", " (XL_EI_TAINT_MUTATE=copy: a test's control)"};
        xl::log("d3d12_xs: XL_EI_TAINT=%s: ExecuteIndirect records of left-out producers%s", names[m], mutations[g_ei_mutate]);
        return m;
    }();
    return mode;
}
static std::atomic<uint64_t> g_taint_left_out[2], g_taint_ranges, g_taint_reason[kTaintReasons], g_taint_cleared,
    g_taint_clean_skips, g_taint_broad, g_taint_narrow_lost, g_taint_ran_noted, g_taint_ran_lost, g_taint_copies;
static std::atomic<uint64_t> g_ei_checked[2], g_ei_hit[2], g_ei_lost[2], g_ei_unknown[2], g_ei_left_out[2],
    g_ei_no_address, g_ei_reads_merged;
static std::atomic<uint64_t> g_ei_said, g_ei_said_unknown, g_ei_said_broad, g_ei_said_lost, g_ei_broad[2];
static constexpr uint64_t kTaintNarrowBytes = 64 * 1024;
static constexpr uint64_t kCopyKey = 0x434f505900000000ull;   // "COPY": the key of left-out copies' taints (audit S5)
static std::atomic<bool> g_copy_tainted;   // a copy was left out once: copies that run are noted from then on
// Which producers' taints ExecuteIndirects met (range hits; unknown: the first unknown producer; across lists), per
// consumer, for the exit log: (producer, consumer, kind) -> count, <= 32 distinct. Under a lock: only on hits and
// unknown taints (no spin on key bits: keys are hashes, any bit may be set).
static constexpr uint32_t kEiPairs = 32;
struct EiPair { uint64_t producer, consumer, count; uint8_t kind; };
static EiPair g_ei_pairs[kEiPairs];
static uint32_t g_ei_pairs_n;
static uint64_t g_ei_pairs_lost;
static SRWLOCK g_ei_pairs_lock = SRWLOCK_INIT;
static void ei_pair_note(uint64_t producer, uint64_t consumer, uint8_t kind) {
    AcquireSRWLockExclusive(&g_ei_pairs_lock);
    uint32_t i = 0;
    while (i < g_ei_pairs_n && !(g_ei_pairs[i].producer == producer && g_ei_pairs[i].consumer == consumer &&
                                 g_ei_pairs[i].kind == kind))
        ++i;
    if (i < g_ei_pairs_n) ++g_ei_pairs[i].count;
    else if (g_ei_pairs_n < kEiPairs) g_ei_pairs[g_ei_pairs_n++] = {producer, consumer, 1, kind};
    else ++g_ei_pairs_lost;
    ReleaseSRWLockExclusive(&g_ei_pairs_lock);
}
static inline const Pipeline* side_pipeline(const List* l, bool compute) {
    const Pipeline* p = compute ? l->compute_pipeline : l->graphics_pipeline;
    return p && p->base ? p->base : p;
}
static inline uint64_t pipeline_name(const Pipeline* p) { return p ? (p->compute ? p->key : p->graphics_key) : 0; }
// The title ranges `p` writes as bound on `l` now: f(lo, hi) for each; returns kTaint* bits for writes not told.
template <class F> static uint8_t taint_writes_resolve(const List* l, const Pipeline* p, bool compute, F&& f) {
    if (!p || !taint_known(p->taint)) return kTaintNoReflection;   // (`known` first: audit S3)
    uint8_t why = p->taint.heap ? kTaintHeap : 0;
    for (uint8_t i = 0; i < p->taint.n; ++i) {
        const auto& w = p->taint.w[i];
        if (w.root_type == 3) {
            const uint32_t first = w.param < 16 ? l->taint_entry[compute][w.param] : 0;
            uint64_t at;
            uint32_t bytes;
            if (!first || !l->view_heap || uint64_t(first) - 1 + w.index > UINT32_MAX ||
                !uav_range_at(l->view_heap, first - 1 + w.index, &at, &bytes)) {
                why |= kTaintEntry;
                continue;
            }
            f(at, at + bytes);
        } else {
            const uint64_t at = w.param < 16 ? l->taint_root_uav[compute][w.param] : 0;
            const Region* r = at ? region_find(at) : nullptr;
            const uint64_t size = r ? region_size(r) : 0;
            if (!r || at - r->base >= size) {
                why |= kTaintRoot;
                continue;
            }
            f(at, r->base + size);
        }
    }
    return why;
}
// A left-out write of [lo, hi) by `key`: a narrow (or exact) one into the slots, deduplicated on (lo, hi, key) (audit
// M4: two producers of one range are two taints); a broad one counted beside them (audit M1).
static void taint_add(EiTaint& t, uint64_t lo, uint64_t hi, uint64_t key, bool exact) {
    if (!exact && hi - lo > kTaintNarrowBytes) {
        ++t.broads;
        g_taint_broad.fetch_add(1, std::memory_order_relaxed);
        for (uint32_t k = 0; k < t.broad; ++k)
            if (t.broad_lo[k] == lo && t.broad_hi[k] == hi && t.broad_key[k] == key) return;
        if (t.broad < EiTaint::kBroad) {
            t.broad_lo[t.broad] = lo;
            t.broad_hi[t.broad] = hi;
            t.broad_key[t.broad++] = key;
        }
        return;
    }
    for (uint32_t k = 0; k < t.n; ++k)
        if (t.lo[k] == lo && t.hi[k] == hi && (t.key[k] == key || g_ei_mutate == kMutateKey)) {
            t.key[k] = key;
            return;
        }
    const uint32_t room = EiTaint::kRanges - (g_ei_mutate == kMutateShared ? (std::min)(t.broads, EiTaint::kRanges) : 0);
    if (t.n >= room) {
        t.narrow_lost = true;
        g_taint_narrow_lost.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    t.lo[t.n] = lo;
    t.hi[t.n] = hi;
    t.key[t.n++] = key;
    g_taint_ranges.fetch_add(1, std::memory_order_relaxed);
}
static void taint_left_out(List* l, bool compute) {
    const Pipeline* p = side_pipeline(l, compute);
    if (p && taint_known(p->taint) && !p->taint.n && !p->taint.heap) {   // writes no buffer UAV
        g_taint_clean_skips.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    EiTaint& t = l->ei;
    const uint64_t key = pipeline_name(p);
    const uint8_t why = taint_writes_resolve(l, p, compute, [&](uint64_t lo, uint64_t hi) { taint_add(t, lo, hi, key, false); });
    if (why) {
        if (!t.unknown) t.unknown_key = key;
        t.unknown |= why;
        for (unsigned i = 0; i < kTaintReasons; ++i)
            if (why & (1u << i)) g_taint_reason[i].fetch_add(1, std::memory_order_relaxed);
    }
    g_taint_left_out[compute].fetch_add(1, std::memory_order_relaxed);
}
// A narrow (or exact) write of [lo, hi) by `key` that reached the host: this recording's taints of the same key it covers
// are cleared (R1), and it is noted in order (audit S1): the queue's taints of the same key it covers are cleared for the
// reads after it, and when the list is left out whole it is a taint there itself (R1b, ei_queue_submit).
static void taint_note_ran(EiTaint& t, uint64_t lo, uint64_t hi, uint64_t key) {
    for (uint32_t k = 0; k < t.n;) {
        if (t.key[k] == key && lo <= t.lo[k] && t.hi[k] <= hi) {
            --t.n;
            t.lo[k] = t.lo[t.n];
            t.hi[k] = t.hi[t.n];
            t.key[k] = t.key[t.n];
            g_taint_cleared.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++k;
        }
    }
    for (uint32_t r = 0; r < t.ran; ++r)
        if (t.ran_key[r] == key && t.ran_lo[r] <= lo && hi <= t.ran_hi[r]) return;   // (noted already, earlier)
    if (t.ran == EiTaint::kRan) {
        t.ran_lost = true;
        g_taint_ran_lost.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    t.ran_lo[t.ran] = lo;
    t.ran_hi[t.ran] = hi;
    t.ran_key[t.ran++] = key;
    g_taint_ran_noted.fetch_add(1, std::memory_order_relaxed);
}
// A dispatch or draw that reached the host: its narrow writes are noted (a broad view clears nothing: audit S2).
static void taint_ran(List* l, bool compute) {
    const Pipeline* p = side_pipeline(l, compute);
    if (!p || !taint_known(p->taint) || !p->taint.n) return;   // (writes no buffer UAV the layer can place)
    EiTaint& t = l->ei;
    const uint64_t key = pipeline_name(p);
    taint_writes_resolve(l, p, compute, [&](uint64_t lo, uint64_t hi) {
        if (hi - lo <= kTaintNarrowBytes) taint_note_ran(t, lo, hi, key);
    });
}
// Every dispatch, draw and ExecuteIndirect: `ran` set just before the host call; a leave-out taints (destructor).
void taint_after(List* l, bool compute, bool ran) {
    if (!ei_taint_mode()) return;
    if (ran) taint_ran(l, compute);
    else taint_left_out(l, compute);
}
// A copy into title memory [at, at + bytes) (audit S5): left out, an exact taint of kCopyKey; one that ran clears those
// it covers and is noted (once a copy was ever left out, or while this recording holds taints).
void taint_copy(List* l, uint64_t at, uint64_t bytes, bool ran) {
    if (!ei_taint_mode() || !at || !bytes || at + bytes < at) return;
    EiTaint& t = l->ei;
    if (!ran) {
        if (g_ei_mutate == kMutateCopy) return;
        taint_add(t, at, at + bytes, kCopyKey, true);
        g_taint_copies.fetch_add(1, std::memory_order_relaxed);
        if (!g_copy_tainted.load(std::memory_order_relaxed)) g_copy_tainted.store(true, std::memory_order_relaxed);
    } else if (t.n || g_copy_tainted.load(std::memory_order_relaxed)) {
        taint_note_ran(t, at, at + bytes, kCopyKey);
    }
}
struct TaintGuard {
    List* l;
    bool compute, ran = false;
    TaintGuard(List* list, bool c) : l(list), compute(c) {}
    ~TaintGuard() { taint_after(l, compute, ran); }
};
static inline bool ranges_meet(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }
// R1: an ExecuteIndirect reading [lo, hi) and [clo, chi) (count; empty when none): true when it is to be left out.
static bool ei_taint_check(List* l, bool compute, uint64_t lo, uint64_t hi, uint64_t clo, uint64_t chi) {
    const uint8_t mode = ei_taint_mode();
    if (!mode) return false;
    const EiTaint& t = l->ei;
    g_ei_checked[compute].fetch_add(1, std::memory_order_relaxed);
    if (!lo) g_ei_no_address.fetch_add(1, std::memory_order_relaxed);
    if (!t.n && !t.narrow_lost && !t.broad && !t.unknown) return false;
    auto meets = [&](uint64_t a, uint64_t b) { return (lo && ranges_meet(a, b, lo, hi)) || (clo && ranges_meet(a, b, clo, chi)); };
    // A narrow taint (a view of <= 64 KiB: record-sized, as 7ddd8310's view of b7d3fdc2's record) is a hit; a broad one
    // (a pool-wide view: d639cccd's 174 MiB view holds b7d3fdc2's records among much else, world run e4) is counted with
    // the unknown ones: the view does not tell which of its bytes the program writes.
    int hit = -1, broad = -1;
    for (uint32_t k = 0; k < t.n && hit < 0; ++k)
        if (meets(t.lo[k], t.hi[k])) hit = int(k);
    for (uint32_t k = 0; k < t.broad && hit < 0 && broad < 0; ++k)
        if (meets(t.broad_lo[k], t.broad_hi[k])) broad = int(k);
    const bool lost = hit < 0 && t.narrow_lost;
    if (hit < 0 && !lost && broad < 0 && !t.unknown) return false;
    const Pipeline* p = side_pipeline(l, compute);
    const uint8_t kind = hit >= 0 ? 0 : lost ? 1 : broad >= 0 ? 2 : 3;
    std::atomic<uint64_t>* const counted[4] = {g_ei_hit, g_ei_lost, g_ei_broad, g_ei_unknown};
    counted[kind][compute].fetch_add(1, std::memory_order_relaxed);
    if (hit >= 0) ei_pair_note(t.key[hit], pipeline_name(p), 1);
    else if (!lost && broad >= 0) ei_pair_note(t.broad_key[broad], pipeline_name(p), 5);
    std::atomic<uint64_t>* const said[4] = {&g_ei_said, &g_ei_said_lost, &g_ei_said_broad, &g_ei_said_unknown};
    const uint64_t n = said[kind]->fetch_add(1, std::memory_order_relaxed);
    if (n < (kind == 0 ? 48u : 8u) || (n & (n - 1)) == 0) {
        const unsigned long long frame = counters.frames.load(std::memory_order_relaxed);
        if (kind == 0 || kind == 2) {
            const uint64_t a = kind ? t.broad_lo[broad] : t.lo[hit], b = kind ? t.broad_hi[broad] : t.hi[hit];
            xl::log("d3d12_xs eitaint: ExecuteIndirect (%s %016llx) reads %#llx..%#llx%s: %s range %#llx..%#llx (%llu bytes) written by "
                    "left-out %016llx (frame %llu; %llu so far)", compute ? "dispatch" : "draw", pipeline_name(p), lo, hi,
                    clo ? " and a count" : "", kind ? "broad" : "narrow", a, b, b - a, kind ? t.broad_key[broad] : t.key[hit],
                    frame, n + 1);
        } else if (kind == 1) {
            xl::log("d3d12_xs eitaint: ExecuteIndirect (%s %016llx) reads %#llx..%#llx after more than %u narrow taints in its "
                    "recording (frame %llu; %llu so far)", compute ? "dispatch" : "draw", pipeline_name(p), lo, hi,
                    EiTaint::kRanges, frame, n + 1);
        } else {
            xl::log("d3d12_xs eitaint: ExecuteIndirect (%s %016llx) reads %#llx..%#llx: unknown taint only, first by %016llx "
                    "(reasons %#x; frame %llu; %llu so far)", compute ? "dispatch" : "draw", pipeline_name(p), lo, hi,
                    t.unknown_key, t.unknown, frame, n + 1);
        }
    }
    if (kind <= 1 ? mode >= 2 : mode == 3) {
        static const uint16_t verdict = xsb::verdict("ExecuteIndirect record's producer was left out");
        static const uint16_t verdict_lost = xsb::verdict("ExecuteIndirect after more than 16 narrow taints in its recording");
        g_ei_left_out[compute].fetch_add(1, std::memory_order_relaxed);
        ++l->calls.standin_draws;
        ++g_skipped_by_verdict[(kind == 1 ? verdict_lost : verdict) & 511];
        return true;
    }
    return false;
}
// R1b: [a, b) an ExecuteIndirect that reaches the host reads (after the last gate: audit N5), into the sorted reads with
// the count of ran entries before it. Never dropped (audit M2): when full, the two neighbours with the least gap become
// one range (a superset; the lesser ran count: fewer clears apply to it).
static void ei_read_note(EiTaint& t, uint64_t a, uint64_t b) {
    uint32_t i = 0;
    for (; i < t.reads && t.read_lo[i] <= a; ++i)
        if (b <= t.read_hi[i]) return;   // within an earlier one (its ran count is not larger)
    if (g_ei_mutate == kMutateReads && t.reads == EiTaint::kReads) {
        g_ei_reads_merged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t tail = t.reads - i;
    memmove(&t.read_lo[i + 1], &t.read_lo[i], tail * sizeof t.read_lo[0]);
    memmove(&t.read_hi[i + 1], &t.read_hi[i], tail * sizeof t.read_hi[0]);
    memmove(&t.read_ran[i + 1], &t.read_ran[i], tail * sizeof t.read_ran[0]);
    t.read_lo[i] = a;
    t.read_hi[i] = b;
    t.read_ran[i] = uint8_t(t.ran);
    if (++t.reads <= EiTaint::kReads) return;
    uint32_t j = 0;
    int64_t least = INT64_MAX;
    for (uint32_t k = 0; k + 1 < t.reads; ++k) {
        const int64_t gap = int64_t(t.read_lo[k + 1]) - int64_t(t.read_hi[k]);
        if (gap < least) {
            least = gap;
            j = k;
        }
    }
    t.read_hi[j] = (std::max)(t.read_hi[j], t.read_hi[j + 1]);
    t.read_ran[j] = (std::min)(t.read_ran[j], t.read_ran[j + 1]);
    const uint32_t rest = t.reads - (j + 2);
    memmove(&t.read_lo[j + 1], &t.read_lo[j + 2], rest * sizeof t.read_lo[0]);
    memmove(&t.read_hi[j + 1], &t.read_hi[j + 2], rest * sizeof t.read_hi[0]);
    memmove(&t.read_ran[j + 1], &t.read_ran[j + 2], rest * sizeof t.read_ran[0]);
    --t.reads;
    g_ei_reads_merged.fetch_add(1, std::memory_order_relaxed);
}
static void ei_reads_note(List* l, uint64_t lo, uint64_t hi, uint64_t clo, uint64_t chi) {
    if (!ei_taint_mode()) return;
    if (lo) ei_read_note(l->ei, lo, hi);
    if (clo) ei_read_note(l->ei, clo, chi);
}

// R1b: per queue, the residual narrow taints of executed lists (<= 32, the program that left each). Sticky marks
// (audit S4): `lost`, a taint did not fit (here, or a list had lost one); `unknown`, a list with an unknown taint ran.
struct QueueTaint {
    static constexpr uint32_t kMax = 32;
    uint64_t lo[kMax], hi[kMax], key[kMax];
    uint32_t n;
    bool lost, unknown;
};
static SRWLOCK g_queue_taint_lock = SRWLOCK_INIT;
static std::atomic<uint64_t> g_queue_taint_added, g_queue_taint_whole, g_queue_taint_cleared, g_queue_taint_lost,
    g_queue_lists_hit, g_queue_lists_left_out, g_queue_unknown_lists, g_queue_lists_lost, g_queue_lists_unknown,
    g_queue_alloc_failed;
// (under g_queue_taint_lock) deduplicated on (lo, hi, key) (audit M4)
static void queue_taint_add(QueueTaint* qt, uint64_t lo, uint64_t hi, uint64_t key) {
    for (uint32_t k = 0; k < qt->n; ++k)
        if (qt->lo[k] == lo && qt->hi[k] == hi && (qt->key[k] == key || g_ei_mutate == kMutateKey)) return;
    if (qt->n == QueueTaint::kMax) {
        qt->lost = true;
        g_queue_taint_lost.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    qt->lo[qt->n] = lo;
    qt->hi[qt->n] = hi;
    qt->key[qt->n++] = key;
    g_queue_taint_added.fetch_add(1, std::memory_order_relaxed);
}
bool ei_queue_submit(Queue* q, List* l, bool left_out) {
    const uint8_t mode = ei_taint_mode();
    if (!mode) return false;
    const EiTaint& t = l->ei;
    if (!q->taint && !t.n && !t.narrow_lost && !t.unknown && !(left_out && (t.ran || t.ran_lost)))
        return false;   // (nothing tainted on this queue yet, nothing to add)
    struct { uint64_t read_lo, read_hi, lo, hi, key; } said{};
    bool hit = false, unsure = false, failed = false;
    AcquireSRWLockExclusive(&g_queue_taint_lock);
    QueueTaint* qt = q->taint;
    if (!qt) {
        qt = new (std::nothrow) QueueTaint{};
        if (qt) {
            q->taint = qt;
            mem::rows[mem::R_TABLES].grow((int64_t)sizeof(QueueTaint));
        } else {
            failed = true;
        }
    }
    if (qt && !left_out) {
        for (uint32_t r = 0; r < t.reads && !hit; ++r)
            for (uint32_t k = 0; k < qt->n && !hit; ++k) {
                if (!ranges_meet(qt->lo[k], qt->hi[k], t.read_lo[r], t.read_hi[r])) continue;
                bool cleared = false;   // the same program ran on a covering narrow view earlier in this recording
                for (uint32_t c = 0; c < t.read_ran[r] && !cleared; ++c)
                    cleared = t.ran_key[c] == qt->key[k] && t.ran_lo[c] <= qt->lo[k] && qt->hi[k] <= t.ran_hi[c];
                if (!cleared) {
                    hit = true;
                    said = {t.read_lo[r], t.read_hi[r], qt->lo[k], qt->hi[k], qt->key[k]};
                }
            }
        if (!hit && t.reads && (qt->lost || qt->unknown)) {
            unsure = true;
            (qt->lost ? g_queue_lists_lost : g_queue_lists_unknown).fetch_add(1, std::memory_order_relaxed);
        }
    }
    const bool refuse = (hit && mode >= 2) || (unsure && mode == 3);
    if (qt) {
        if (!left_out && !refuse)   // its writes ran: they clear what they cover of the same program (key)
            for (uint32_t c = 0; c < t.ran; ++c)
                for (uint32_t k = 0; k < qt->n;) {
                    if (qt->key[k] == t.ran_key[c] && t.ran_lo[c] <= qt->lo[k] && qt->hi[k] <= t.ran_hi[c]) {
                        --qt->n;
                        qt->lo[k] = qt->lo[qt->n];
                        qt->hi[k] = qt->hi[qt->n];
                        qt->key[k] = qt->key[qt->n];
                        g_queue_taint_cleared.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ++k;
                    }
                }
        // its residual taints always (audit M3: also when it is left out whole, or has nothing for the host); left out
        // whole, what its writers wrote did not happen either (audit S1)
        const bool whole = left_out || refuse;
        if (!(refuse && g_ei_mutate == kMutateWhole)) {   // (the control: a list this check leaves out leaves nothing)
            for (uint32_t i = 0; i < t.n; ++i) queue_taint_add(qt, t.lo[i], t.hi[i], t.key[i]);
            if (t.narrow_lost) qt->lost = true;
            if (whole) {
                for (uint32_t c = 0; c < t.ran; ++c) queue_taint_add(qt, t.ran_lo[c], t.ran_hi[c], t.ran_key[c]);
                g_queue_taint_whole.fetch_add(t.ran, std::memory_order_relaxed);
                if (t.ran_lost) qt->lost = true;
            }
        }
        if (t.unknown) {
            g_queue_unknown_lists.fetch_add(1, std::memory_order_relaxed);
            qt->unknown = true;
        }
    }
    ReleaseSRWLockExclusive(&g_queue_taint_lock);
    // (logs outside the lock: audit N2)
    if (failed && g_queue_alloc_failed.fetch_add(1, std::memory_order_relaxed) == 0)
        xl::log("d3d12_xs eitaint: no memory for queue %p's taint set (%zu bytes): its lists are not checked across lists "
                "(R1b) until one is made (counted)", q, sizeof(QueueTaint));
    if (hit) {
        ei_pair_note(said.key, 0, 4);
        const uint64_t n = g_queue_lists_hit.fetch_add(1, std::memory_order_relaxed);
        if (n < 32 || (n & (n - 1)) == 0)
            xl::log("d3d12_xs eitaint: list %p on queue %p: an ExecuteIndirect reads %#llx..%#llx, in %#llx..%#llx (%llu bytes) "
                    "left tainted by %016llx in an earlier list (frame %llu; %llu so far)%s", l, q, said.read_lo, said.read_hi,
                    said.lo, said.hi, said.hi - said.lo, said.key, (unsigned long long)counters.frames.load(std::memory_order_relaxed),
                    n + 1, mode == 1 ? " (count only)" : "");
    }
    if (refuse) g_queue_lists_left_out.fetch_add(1, std::memory_order_relaxed);
    return refuse;
}
void ei_queue_forget(Queue* q) {
    AcquireSRWLockExclusive(&g_queue_taint_lock);
    if (q->taint) {
        delete q->taint;
        q->taint = nullptr;
        mem::rows[mem::R_TABLES].grow(-(int64_t)sizeof(QueueTaint));
    }
    ReleaseSRWLockExclusive(&g_queue_taint_lock);
}
uint64_t ei_taint_test_counter(const char* name) {
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    static const Row rows[] = {{"taint_left_out_compute", &g_taint_left_out[1]}, {"taint_left_out_graphics", &g_taint_left_out[0]},
                               {"taint_ranges", &g_taint_ranges}, {"taint_cleared", &g_taint_cleared},
                               {"taint_broad", &g_taint_broad}, {"taint_narrow_lost", &g_taint_narrow_lost},
                               {"taint_ran_noted", &g_taint_ran_noted}, {"taint_copies", &g_taint_copies},
                               {"taint_unknown_entry", &g_taint_reason[2]}, {"taint_unknown_reflection", &g_taint_reason[0]},
                               {"ei_checked", &g_ei_checked[1]}, {"ei_hit", &g_ei_hit[1]}, {"ei_unknown", &g_ei_unknown[1]},
                               {"ei_left_out", &g_ei_left_out[1]}, {"ei_broad", &g_ei_broad[1]}, {"ei_draw_hit", &g_ei_hit[0]},
                               {"ei_lost", &g_ei_lost[1]}, {"ei_reads_merged", &g_ei_reads_merged},
                               {"queue_lists_hit", &g_queue_lists_hit}, {"queue_lists_left_out", &g_queue_lists_left_out},
                               {"queue_taint_added", &g_queue_taint_added}, {"queue_taint_cleared", &g_queue_taint_cleared},
                               {"queue_taint_whole", &g_queue_taint_whole}, {"queue_taint_lost", &g_queue_taint_lost},
                               {"queue_lists_lost", &g_queue_lists_lost}};
    for (const Row& r : rows)
        if (!strcmp(r.name, name)) return r.value->load();
    return ~0ull;
}
static void ei_taint_log() {
    xl::log("d3d12_xs eitaint (XL_EI_TAINT mode %u): left out dispatches / draws that write buffer UAVs %llu / %llu (writing "
            "none: %llu); narrow ranges tainted %llu (left-out copies %llu), cleared by a later covering run %llu, lost (more "
            "than %u in a recording) %llu; broad ranges counted %llu; narrow writes that ran noted %llu, lost (more than %u) "
            "%llu; unknown reasons:", ei_taint_mode(), g_taint_left_out[1].load(), g_taint_left_out[0].load(),
            g_taint_clean_skips.load(), g_taint_ranges.load(), g_taint_copies.load(), g_taint_cleared.load(), EiTaint::kRanges,
            g_taint_narrow_lost.load(), g_taint_broad.load(), g_taint_ran_noted.load(), EiTaint::kRan, g_taint_ran_lost.load());
    for (unsigned i = 0; i < kTaintReasons; ++i) xl::log("d3d12_xs eitaint   %llu %s", g_taint_reason[i].load(), kTaintReasonNames[i]);
    xl::log("d3d12_xs eitaint ExecuteIndirects dispatch / draw: checked %llu / %llu, narrow range hit %llu / %llu, after a lost "
            "narrow taint %llu / %llu, broad range only %llu / %llu, unknown taint only %llu / %llu, left out %llu / %llu, "
            "without a title address %llu; reads merged %llu",
            g_ei_checked[1].load(), g_ei_checked[0].load(), g_ei_hit[1].load(), g_ei_hit[0].load(), g_ei_lost[1].load(),
            g_ei_lost[0].load(), g_ei_broad[1].load(), g_ei_broad[0].load(), g_ei_unknown[1].load(), g_ei_unknown[0].load(),
            g_ei_left_out[1].load(), g_ei_left_out[0].load(), g_ei_no_address.load(), g_ei_reads_merged.load());
    AcquireSRWLockShared(&g_ei_pairs_lock);
    for (uint32_t i = 0; i < g_ei_pairs_n; ++i) {
        const EiPair& e = g_ei_pairs[i];
        xl::log("d3d12_xs eitaint   ExecuteIndirect %016llx met %s %016llx: %llu times", e.consumer,
                e.kind == 4 ? "(a list, across lists) a narrow range of left-out" : e.kind == 1 ? "a narrow range of left-out" :
                "a broad range of left-out", e.producer, e.count);
    }
    if (g_ei_pairs_lost) xl::log("d3d12_xs eitaint   (%llu more, past 32 pairs)", g_ei_pairs_lost);
    ReleaseSRWLockShared(&g_ei_pairs_lock);
    xl::log("d3d12_xs eitaint across lists (R1b): queue taints added %llu (of them written in lists left out whole %llu), "
            "cleared %llu, lost (set full) %llu; lists hit %llu, left out whole %llu; lists with an unknown residual %llu; "
            "lists with ExecuteIndirects on a queue that lost a taint %llu, that took an unknown one %llu; sets not made "
            "(no memory) %llu",
            g_queue_taint_added.load(), g_queue_taint_whole.load(), g_queue_taint_cleared.load(), g_queue_taint_lost.load(),
            g_queue_lists_hit.load(), g_queue_lists_left_out.load(), g_queue_unknown_lists.load(), g_queue_lists_lost.load(),
            g_queue_lists_unknown.load(), g_queue_alloc_failed.load());
}

// Record only draws with a ready pipeline, backing for the index buffer, and its sampler block.
static inline bool draw_allowed(List* l, bool indexed) {
    if (l->graphics != kRun) {
        if (l->graphics == kSkipPending) {
            l->calls.pending_draws++;
        } else {
            l->calls.standin_draws++;
            g_skipped_by_verdict[list_skip_verdict(l->graphics, l->graphics_verdict) & 511].fetch_add(1, std::memory_order_relaxed);
        }
        return false;
    }
    windows_ready(l, false);   // heap windows: the side's tables in a window that shows them all (xs_windows.cpp)
    if (l->failed_tables[0] && failed_table_verdict(l, false)) return false;
    if (!root_views_ok(l, false)) return false;
    if (!bind_global_window(l, false)) return false;
    if (indexed && l->index_unbacked) {
        l->calls.unindexed_draws++;
        return false;
    }
    // Typed view classes last (audit S3): it registers submission checks and sets the class constant, which only a
    // command that is issued may do.
    if (!typed_views_ok(l, false)) return false;
    l->calls.draws++;
    l->calls.rect_draws += l->rect;
    static std::atomic<long> said;
    if (said.load(std::memory_order_relaxed) < 12 && said.fetch_add(1) < 12) {
        xl::log("d3d12_xs: draw on the host: pipeline %p%s, %s, vertex buffers %s, root views %s, frame %llu",
                l->graphics_pipeline, l->rect ? " (rectangles)" : "", indexed ? "indexed" : "not indexed",
                l->vertex_unbacked ? "with unbacked title memory" : "backed or none",
                l->root_zero_graphics ? "partly the zero buffer" : "backed or none", counters.frames.load());
    }
    l->calls.draws_zero_vertices += l->vertex_unbacked;
    l->calls.draws_zero_root += l->root_zero_graphics;
    l->calls.draws_null_read += l->root_zero_graphics && l->root_memo[0] == kRootMemoNullRead;
    return true;
}
template<bool profile>
static void D3DAPI draw(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT first_vertex,
                        UINT first_instance) {
    TaintGuard taint(L(list), false);
    if (draw_allowed(L(list), false)) {
        taint.ran = true;
        work(L(list));
        uint32_t sample;
        if constexpr (profile) sample = timing_program_begin(L(list), false);
        if (g_dred_markers) {
            dred_marker(L(list), false, vertices, instances, first_vertex);
        }
        H(list)->DrawInstanced(vertices, instances, first_vertex, first_instance);
        if constexpr (profile) timing_program_end(L(list), sample);
    }
}
template<bool profile>
static void D3DAPI draw_indexed(ID3D12GraphicsCommandList* list, UINT indices, UINT instances, UINT first_index,
                                INT base_vertex, UINT first_instance) {
    TaintGuard taint(L(list), false);
    if (draw_allowed(L(list), true)) {
        taint.ran = true;
        work(L(list));
        uint32_t sample;
        if constexpr (profile) sample = timing_program_begin(L(list), false);
        if (g_dred_markers) {
            dred_marker(L(list), false, indices, instances, first_index,
                        host::D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED);
        }
        H(list)->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
        if constexpr (profile) timing_program_end(L(list), sample);
    }
}
// Sample title-side arguments while a middleware job is gated too. A record
// sampled on the CPU is explicitly identified as a recording-time observation.
static void trace_raw_arguments(List* l) {
    static const bool enabled = GetEnvironmentVariableW(L"XL_D3D_RAW_TRACE",nullptr,0) != 0;
    if (!enabled || !g_dred_markers || !l->dred_roots || !l->compute_pipeline) return;
    const Pipeline* p = l->compute_pipeline->base ? l->compute_pipeline->base : l->compute_pipeline;
    if (p->state.load(std::memory_order_acquire) == kPipelinePending || !p->global_window || !p->dred_reflection) return;
    struct Sample { std::atomic<uint64_t> key{}; std::atomic<unsigned> calls{}; };
    static Sample samples[256];
    if (!p->key) return;
    unsigned observation = 0;
    for (unsigned i=0;i<256;++i) {
        auto& slot=samples[(p->key+i)%256];
        uint64_t key=slot.key.load(std::memory_order_relaxed);
        if (!key) slot.key.compare_exchange_strong(key,p->key);
        if (key && key!=p->key) continue;
        observation=slot.calls.fetch_add(1,std::memory_order_relaxed)+1;
        break;
    }
    if (observation!=1 && observation!=32 && observation!=512) return;
    const auto* refl = static_cast<const Reflection*>(p->dred_reflection);
    char hash[33]{};
    for (unsigned i=0;i<16;++i) sprintf_s(hash+2*i,3,"%02x",refl->hash[i]);
    auto describe = [&](const char* source, unsigned root, unsigned word, uint64_t va) {
        xl_mem_info q{};
        if (!xl_mem_query((void*)va,&q)) {
            if (source[0]=='r' && observation==1)
                xl::log("d3d12_xs raw trace %s %s root %u word %u value %#llx outside xmem",hash,source,root,word,va);
            return;
        }
        xl::log("d3d12_xs raw trace %s group %u pipeline use %u %s root %u word %u VA %#llx class %s BAR %u physical home %u page %u state %u",
                hash,unsigned(p->group!=nullptr),l->compute,source,root,word,va,xl_mem_class_name(q.cls),
                unsigned((q.kind & XL_MEM_BAR)!=0),q.home,q.page,q.state);
    };
    xl::log("d3d12_xs raw trace %s compute key %016llx job group %u recording use %u",hash,p->key,unsigned(p->group!=nullptr),l->compute);
    const auto& side=l->dred_roots->sides[1];
    for (unsigned i=0;l->root_compute && i<l->root_compute->layout_params && i<64;++i) {
        if (l->root_compute->param_kind[i]==kParamConstants) {
            unsigned off=constant_base(l->root_compute,i);
            for (unsigned j=0;j+1<l->root_compute->param_values[i] && off+j+1<64;j+=2)
                if (((side.known>>(off+j))&3)==3)
                    describe("constant pair",i,j,uint64_t(side.constants[off+j+1])<<32 | side.constants[off+j]);
        } else if (side.args[i].title && !side.args[i].entries) {
            uint64_t va=side.args[i].title;
            // Command-allocator uploads have a host mapping outside xmem. The
            // recording allocator owns these pages until the list closes.
            uint64_t upload_left = 0;
            const auto* allocator = l->allocator;
            for (auto* page = allocator && allocator->current ? allocator->pages : nullptr;
                 page; page = page->next) {
                const bool current = page == allocator->current;
                const uint64_t limit = current ? allocator->used : page->bytes;
                const uint64_t offset = va - reinterpret_cast<uint64_t>(page->cpu);
                if (offset < limit) {
                    upload_left = limit - offset;
                    xl::log("d3d12_xs raw trace %s root view root %u VA %#llx command allocator upload block %u",
                            hash, i, va, unsigned(page->place.block));
                    break;
                }
                if (current) break;
            }
            if (!upload_left) describe("root view",i,0,va);
            // The first records and the byte-64 field are recording-time samples.
            // This explicit trace allows a few small reads from CPU-visible WC too.
            unsigned stride=0;
            for (const auto& binding:refl->bindings)
                if (binding.root_param==i && binding.root_type==1 && binding.cls==0) stride=binding.stride;
            // A page hold stabilizes physical storage. ReadProcessMemory also
            // checks accessibility for a private view released concurrently.
            const unsigned offsets[]={0,24,64,stride,2*stride};
            for (unsigned j=0;j<(stride>=8 && stride<=256 ? 5u : 3u);++j) {
                const unsigned byte=offsets[j];
                xl_mem_info q{};
                const auto* at=reinterpret_cast<const void*>(va+byte);
                if (upload_left) {
                    uint64_t pair = 0;
                    SIZE_T bytes = 0;
                    if (byte + sizeof(pair) <= upload_left &&
                        ReadProcessMemory(GetCurrentProcess(), at, &pair, sizeof(pair), &bytes) && bytes == sizeof(pair))
                        describe("record field", i, byte/4, pair);
                    continue;
                }
                const bool held=xl_mem_hold(at,&q);
                if (!held && !xl_mem_query(at,&q)) continue;
                const bool accessible=held || q.state==XL_MEM_AT_PRIVATE ||
                                      (q.state==XL_MEM_AT_ALIAS && q.page==~0u);
                uint64_t payload=0; SIZE_T bytes=0;
                if (accessible && q.here && (held || (q.kind & XL_MEM_CPU_READ)) &&
                    q.page_offset<=65536-8 &&
                    ReadProcessMemory(GetCurrentProcess(),q.here,&payload,8,&bytes) && bytes==8)
                    describe("record field",i,byte/4,payload);
                if (held) xl_mem_unhold(q.page);
            }
        }
    }
}
static std::atomic<uint64_t> g_compute_table_refusals, g_float_input_served, g_float_input_refused;
enum TypedRefusal { TypedUnproven, TypedSrvFloat, TypedSrvUint, TypedUavFloat, TypedUavUint, TypedVolumeUint,
                    TypedCapacity, TypedConstant, TypedUnresolved, TypedPacking, TypedPackedAtomic, TypedR32Texel, ConvertLog, ConvertExp, ConvertRcp, ConvertRtv, ConvertUnorm, ConvertAssumption, ConvertUnknown, ConvertDecoded, TypedCheckMemory, TypedExactCapacity, TypedRefusalCount };
static std::atomic<uint64_t> g_typed_refusals[TypedRefusalCount], g_channel_class_binds, g_channel_class_float;
// srvfix: commands admitted with a slot matched as the title's own null SRV (xs_float_views.h TitleNull); the SRVs
// written so (xs_device.cpp)
static std::atomic<uint64_t> g_title_null_served;
extern std::atomic<uint64_t> g_title_null_srvs;
// (translator 106) the graphics share of the above: draws that set the class dword, and refusals of draws
static std::atomic<uint64_t> g_typed_refusals_graphics[TypedRefusalCount];   // (the draws: ListCalls::channel_class_draws)
static std::atomic<uint64_t> g_volume_packing_formats[256];
// vol32: a refusal names only the first bad volume slot of a command. Every bad slot of a refused command is counted here
// by why and by its descriptor format byte (stats line "volume bad slot"), so what stands behind the first one is
// visible. Diagnostic only, on the refusal path (no cost for admitted commands).
enum VolumeBad { BadNoUav, BadLayerNull, BadTexture2D, BadNotVolume, BadClass, BadFormat, VolumeBadCount };
static const char* const kVolumeBad[VolumeBadCount] = {
    "no UAV view known in the slot (an SRV, an unwritten or invalidated entry)",
    "a null view the layer wrote for a title resource (no host object or an unusable format)",
    "a Texture2D view",
    "an exact store format, but no Texture3D view of a host resource (a buffer, 1D or 2D-array view; a title null view "
    "under XL_TITLE_NULL_VOLUME=0)",
    "a format without an exact packing proof; the store's evidence is of the other class",
    "a format without an exact packing proof (no evidence class)"};
static std::atomic<uint64_t> g_volume_bad[VolumeBadCount][256];
static void count_bad_volume_slots(const xsb::TypedViewWord& w, uint64_t bad, unsigned (*format_of)(const void*, uint32_t),
                                   const void* ctx) {
    for (; bad; bad &= bad - 1) {
        const uint32_t bit = std::countr_zero(bad);
        const unsigned format = format_of(ctx, w.first + bit) & 255;
        VolumeBad why = BadFormat;
        if (!format) why = BadNoUav;
        else if (format == kLayerNullUav) why = BadLayerNull;
        else if (format >= kR32UintUav) why = BadTexture2D;
        else if (exact_volume_format(static_cast<host::DXGI_FORMAT>(format))) why = BadNotVolume;
        else if (((w.volume_floats | w.volume_uints) >> bit) & 1u) why = BadClass;
        g_volume_bad[why][format].fetch_add(1, std::memory_order_relaxed);
    }
}
static const char* volume_format_refusal(unsigned format) {
    return exact_volume_format(static_cast<host::DXGI_FORMAT>(format)) ? ", no backed Texture3D view proven" : "";
}
static const char* const kTypedReasons[TypedRefusalCount] = {
    "typed SRV/UAV has no proven bound channel class",
    "float typed SRV bound to an unsigned integer view",
    "integer typed SRV bound to a float-channel view",
    "float typed UAV bound to an unsigned integer view",
    "integer typed UAV bound to a float-channel view",
    "integer volume store bound to a backed float-channel Texture3D UAV at recording",
    "recording has more than 32,768 volatile typed view words",
    "typed Texture2D twins need the derived signature's channel-class constant",
    "typed SRV/UAV outside a fixed root table has no bound format proof",
    "volume store bound to a format without an exact packing proof",
    "packed 64-bit image load and atomic need a proven R32G32_UINT Texture2D UAV",
    "exact texture access needs a proven R32_UINT Texture2D view",
    "unemulated binary32 log2", "unemulated binary32 exp2", "unemulated binary32 reciprocal",
    "unemulated render-target output conversion", "unemulated float typed store to UNORM",
    "UNORM volume packing (RGB10A2, RGBA8) assumes PC GFX10.3 rounding", "float typed store with unknown indexed or unbound format",
    "sRGB or BC1-5 view loaded through a channel-class twin (decode not bit-exact)",
    "no memory for a typed view check block",
    "recording has more than 128 exact Texture2D view check words"
};
static bool typed_refusal(List* l, uint64_t key, TypedRefusal why, uint32_t param = 0, uint32_t slot = 0, unsigned format = 0,
                          bool graphics = false) {
    // The verdict ids resolved once (audit S1: xsb::verdict normalises and scans its table per call).
    static const struct Ids {
        uint16_t id[TypedRefusalCount];
        Ids() { for (unsigned i = 0; i < TypedRefusalCount; ++i) id[i] = xsb::verdict(kTypedReasons[i]); }
    } ids;
    const auto earlier = g_typed_refusals[why].fetch_add(1, std::memory_order_relaxed);
    if (graphics) g_typed_refusals_graphics[why].fetch_add(1, std::memory_order_relaxed);
    if (why == TypedPacking) {
        if (format == kPackedAtomicUav) format = host::DXGI_FORMAT_R32G32_UINT;
        if (format == kR32UintSrv || format == kR32UintUav) format = host::DXGI_FORMAT_R32_UINT;
        if (g_volume_packing_formats[format].fetch_add(1, std::memory_order_relaxed) < 16)
            xl::log("d3d12_xs typed view: program %016llx root %u slot %u: %s (%s %u%s)",
                    key, param, slot, kTypedReasons[why], volume_format_name(format), format, volume_format_refusal(format));
    } else if (earlier < 16) {
        xl::log("d3d12_xs typed view: program %016llx root %u slot %u: %s", key, param, slot, kTypedReasons[why]);
    }
    ++l->calls.standin_draws;
    ++g_skipped_by_verdict[ids.id[why] & 511];
    return false;
}

// XL_TYPED_INDEXED (lead decision 2026-12-04, audit B1). A typed SRV/UAV a program reaches outside a fixed root table
// (heap-indexed, ResourceDescriptorHeap[], a root view: Binding::root_type != 3) has no bound-format proof yet: the
// module cannot say which view class the entry holds when the draw runs. Default (unset): the draw or dispatch is issued
// as translator 81 issued it (the program's own declaration, no class check), counted (stats line "outside table served")
// and named once per program (at most 256 lines). This is an OPEN EXACTNESS GAP until the indexed proof lands
// (README.md "Translator 88 typed views"). XL_TYPED_INDEXED=refuse leaves such commands out by name instead
// ("typed SRV/UAV outside a fixed root table has no bound format proof"), the strict exact-or-refused behaviour; it
// drops about 45 % of the translated graphics pipelines (10,236 keys, viewtype REPORT.md). The fixed-table typed views
// of the same program are checked either way.
static const bool g_typed_indexed_refuse = [] {
    wchar_t v[8];
    // XL_TYPED_INDEXED=refuse: typed views outside a fixed root table are refused by name; unset: issued unchecked
    // (translator 81's behaviour), counted and named; an OPEN EXACTNESS GAP (README.md "Translator 88 typed views")
    return GetEnvironmentVariableW(L"XL_TYPED_INDEXED", v, 8) == 6 && !_wcsicmp(v, L"refuse");
}();
static std::atomic<uint64_t> g_typed_indexed_programs;   // (the commands: ListCalls::typed_unchecked, per list)
static std::atomic<uint64_t> g_typed_indexed_keys[512];   // program keys already named (open addressing, never cleared)
static void typed_indexed_served(List* l, const Pipeline* p, uint64_t key, bool compute) {
    ++l->calls.typed_unchecked;   // (summed at Close: no shared atomic per draw)
    auto& said = const_cast<Pipeline*>(p)->typed_indexed_said;   // (a flag of ours; the title never reads it)
    if (said.load(std::memory_order_relaxed) || said.exchange(1, std::memory_order_relaxed)) return;
    // First draw of this pipeline: is its program new? Pipelines sharing a program are said once.
    const uint64_t k = key ? key : 1;
    const uint32_t hash = uint32_t((k ^ (k >> 29)) * 0x9e3779b97f4a7c15ull >> 55);
    for (uint32_t i = 0; i < _countof(g_typed_indexed_keys); ++i) {
        auto& at = g_typed_indexed_keys[(hash + i) & (_countof(g_typed_indexed_keys) - 1)];
        uint64_t seen = at.load(std::memory_order_relaxed);
        if (!seen && at.compare_exchange_strong(seen, k, std::memory_order_relaxed)) {
            const uint64_t n = g_typed_indexed_programs.fetch_add(1, std::memory_order_relaxed);
            if (n < 256)
                xl::log("d3d12_xs typed view: %s program %016llx has a typed SRV/UAV outside a fixed root table without "
                        "a bound format proof; issued as in translator 81 (open exactness gap; XL_TYPED_INDEXED=refuse "
                        "leaves it out)%s", compute ? "compute" : "graphics", key,
                        n == 255 ? " (the last such line: more are counted)" : "");
            return;
        }
        if (seen == k) return;
    }
}

// XL_UNEMULATED_CONVERT=refuse leaves commands with the named conversion gaps out.
// Unset keeps host conversion and the measured PC Radeon RGB10A2 rule.
static const bool g_convert_refuse = [] {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"XL_UNEMULATED_CONVERT", v, 8) == 6 && !_wcsicmp(v, L"refuse");
}();
static bool conversion_ok(List* l, const Pipeline* p, uint64_t key, uint8_t gaps) {
    auto& named = const_cast<Pipeline*>(p)->conversion_named;
    uint8_t fresh = gaps & ~named.load(std::memory_order_relaxed);
    if (fresh) fresh &= ~named.fetch_or(fresh, std::memory_order_relaxed);
    for (unsigned bits = gaps; bits; bits &= bits - 1) {
        const unsigned i = std::countr_zero(bits);
        ++l->calls.conversion_calls[i];
        if (fresh & (1u << i)) xl::log("d3d12_xs conversion: program %016llx %s (%s)", key,
            kTypedReasons[ConvertLog + i], g_convert_refuse ? "refuse" : "default");
    }
    return !g_convert_refuse || typed_refusal(l, key, TypedRefusal(ConvertLog + std::countr_zero(unsigned(gaps))));
}

static const bool g_test_class_flip = GetEnvironmentVariableW(L"XL_TEST_CLASS_FLIP", nullptr, 0) != 0;   // (tests only)
// Translator 111 (black107; AUDIT-fable of ctwins B1): a volume twin whose stored words carry evidence (TypedViewWord::
// volume_floats / volume_uints) is served WITHOUT the exact packing proof when the bound view's class is the evidence's
// class: exactly what 106 did with its single declaration of that class (the twin's arm of that class is the same
// store: raw words to a uint view, asfloat / f16tof32 words to a float view; the RGB10A2 selector bit stays 0 because
// such a view is not exact-proven), with a float store to a UNORM view counted as the same named conversion as for 2D
// stores (gap 16). The slot's class is checked again at submission like any twin (word.floats / word.uints).
// XL_VOLUME_EVIDENCE=0 (control only): 107's behaviour, every volume slot needs the proof (the LUT bakes are refused).
static const bool g_volume_evidence = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_VOLUME_EVIDENCE", v, 4) == 1 && v[0] == L'0');
}();
static std::atomic<uint64_t> g_volume_evidence_served;
// The evidence slots of `w` served by their class on views of class `floats` / `uints` (relative to w.first) that have no
// exact packing proof (`exact`).
static uint64_t volume_evidence_slots(const xsb::TypedViewWord& w, uint64_t floats, uint64_t uints, uint64_t exact) {
    if (!g_volume_evidence) return 0;
    return w.packed_slots() & ~exact & ((w.volume_floats & floats & ~uints) | (w.volume_uints & uints & ~floats));
}
// XL_TEST_CLASS_DIRECT=1 (tests only, the control of case 13's cut list): the graphics class dword is set on the host
// list directly, past the cut shadow, as the branch did before the merge with syncsplit (audit F1)
static const bool g_test_class_direct = GetEnvironmentVariableW(L"XL_TEST_CLASS_DIRECT", nullptr, 0) != 0;
// Tests only (xstest --volume-race, vol32 audit S1 / S2): a one-shot step on the arming thread inside typed_views_ok, at
// point 1 between the first pass's ExactStore and Unorm8 reads of a volume word (non-ring), at point 2 between the first
// pass and the second (check words). Unarmed it costs one relaxed load of a flag no title sets.
// Controls: XL_TEST_UNORM8_FIRST=1 reads Unorm8 before ExactStore in the first pass (the order before audit S2);
// XL_TEST_RECHECK_MASK=1 masks the second pass's packing checks with its own by_class (the code before audit S1).
static std::atomic<bool> g_typed_step_armed{false};
static thread_local unsigned g_typed_step_point;
static thread_local void (*g_typed_step)(void*);
static thread_local void* g_typed_step_context;
extern "C" void XsTestTypedViewsStep(unsigned point, void (*step)(void*), void* context) {
    g_typed_step_point = point;
    g_typed_step = step;
    g_typed_step_context = context;
    g_typed_step_armed.store(true, std::memory_order_relaxed);
}
static void typed_step(unsigned point) {
    if (!g_typed_step_armed.load(std::memory_order_relaxed) || !g_typed_step || g_typed_step_point != point) return;
    auto step = g_typed_step;
    g_typed_step = nullptr;
    step(g_typed_step_context);
}
static const bool g_test_unorm8_first = GetEnvironmentVariableW(L"XL_TEST_UNORM8_FIRST", nullptr, 0) != 0;
static const bool g_test_recheck_mask = GetEnvironmentVariableW(L"XL_TEST_RECHECK_MASK", nullptr, 0) != 0;
template<bool Compute> static bool d16_views_proven(List* l,const Pipeline* p);
bool typed_views_ok(List* l, bool compute) {
    const Pipeline* p = compute ? l->compute_pipeline : l->graphics_pipeline;
    if (p && p->base) p = p->base;
    if (!p || (!p->typed_view_words && !p->typed_unresolved && !p->conversion_gaps && (compute || !p->d16_count))) return true;
    const auto* root = compute ? l->root_compute : l->root_graphics;
    auto table = [&](uint32_t parameter) {
        const auto& t = l->compute_tables[parameter];
        return compute ? List::GraphicsTable{t.gpu, t.entry, t.span} : l->graphics_tables[parameter];
    };
    const uint64_t bound = compute ? l->compute_view_tables_bound : l->graphics_view_tables_bound;
    auto* heap = l->view_heap;
    const uint64_t key = compute ? p->key : p->graphics_key;
    // every refusal here also counts in the graphics share when this is a draw (audit F11: one place, not per call)
    auto refuse = [&](TypedRefusal why, uint32_t param = 0, uint32_t slot = 0, unsigned format = 0) {
        return typed_refusal(l, key, why, param, slot, format, !compute);
    };
    // A static table's promise covers only the entries its signature declares: a word reaching past them (the bound
    // span is max(declared, read)) is checked at submission like a volatile one (audit F5; the raw-UAV rule).
    auto static_word = [&](uint32_t parameter, uint32_t last) {
        return root && (root->static_view_tables & (1ull << parameter)) && root->table_span && parameter < root->params &&
               last < root->table_span[parameter];
    };
    if (p->typed_unresolved && g_typed_indexed_refuse) return refuse(TypedUnresolved);
    if (p->channel_classes && (!root || root->class_param == 0xff)) return refuse(TypedConstant);

    uint32_t bits = 0, direct_words = 0, direct_exact = 0;
    bool title_null_used = false;   // srvfix: a slot matched as the title's own null view (counted once admitted)
    uint8_t gaps = p->conversion_gaps;
    bool evidence_served = false;   // a volume slot served by its evidence class (counted once the command is admitted)
    for (uint32_t i = 0; i < p->typed_view_words; ++i) {
        const auto& w = p->typed_views[i];
        const auto t = table(w.parameter);
        const uint64_t required = w.floats | w.uints | w.twins;
        const uint32_t last = w.first + 63u - std::countl_zero(required ? required : w.float_stores);
        const uint64_t table_bit = 1ull << w.parameter;
        if (!heap || !(bound & table_bit) || t.span == UINT32_MAX || last >= t.span ||
            t.entry >= heap->count || last >= heap->count - t.entry) {
            if (!required) { gaps |= 64; continue; }
            return refuse(TypedUnproven, w.parameter, last);
        }
        const uint32_t first = t.entry + w.first;
        const bool ring = heap->ring && !windows_direct(heap, t.gpu);
        auto plane = [&](unsigned id) {
            return ring ? ring_view_plane(l, t.gpu, w.first, id) : float_view_mask(heap, first, id);
        };
        uint64_t floats = plane(TypedFloat), uints = plane(TypedUint);
        // srvfix: the title's own null SRVs read 0s in either class: the class the program wants (xs_float_views.h)
        if (const uint64_t any = plane(TitleNull) & w.slots() & ~w.uavs) {
            title_null_classes(any, w.floats | w.twins, floats, uints);
            title_null_used = true;
        }
        const uint64_t volumes = w.packed_slots();
        for (uint64_t left = w.packed_atomics | w.r32_texels; left; left &= left - 1) {
            const uint32_t bit = std::countr_zero(left);
            const bool packed = (w.packed_atomics >> bit) & 1u;
            const uint8_t format = packed ? kPackedAtomicUav : (w.uavs >> bit & 1u) ? kR32UintUav : kR32UintSrv;
            const bool proven = ring ? ring_volume_format(l, t.gpu, w.first + bit) == format
                                     : descriptor_exact_texture_view(heap, first + bit, format);
            if (!proven) {
                // Diagnostics only on the first named refusals. In particular,
                // DRED's mirror format alone cannot tell whether the bound
                // descriptor had a completed publication or was in the ring.
                const auto why = packed ? TypedPackedAtomic : TypedR32Texel;
                if (g_typed_refusals[why].load(std::memory_order_relaxed) < 16)
                    xl::log("d3d12_xs exact view: program %016llx entry %u ring %u proof byte %u wanted %u publication %08x",
                            key, first + bit, unsigned(ring),
                            ring ? ring_volume_format(l, t.gpu, w.first + bit)
                                 : unsigned(static_cast<uint8_t>(volume_formats_at(heap, first + bit))),
                            unsigned(format), descriptor_publication(heap, first + bit));
                return refuse(why, w.parameter, w.first + bit);
            }
        }
        if (w.float_stores) {
            const uint32_t available = (std::min)(t.span, heap->count - t.entry) - w.first;
            if (available < 64 && (w.float_stores >> available)) gaps |= 64;
            const uint64_t visible = available < 64 ? (1ull << available) - 1 : ~0ull;
            if (plane(UnormUav) & w.float_stores & visible) gaps |= 16;
        }
        if (volumes) {
            // vol32: an R8G8B8A8_UNORM volume's proof holds only with the program's 8-bit UNORM selectors (translator
            // 114); without them (no room, an older stage entry) the slot is as before vol32: by its evidence class or
            // refused
            // ExactStore first, then Unorm8: write_float_bits publishes Unorm8 before ExactStore, so a proof seen here
            // comes with its Unorm8 bit (vol32 audit S2)
            uint64_t proof, unorm8;
            if (!g_test_unorm8_first) {
                proof = plane(ExactStore);
                if (!ring) typed_step(1);
                unorm8 = plane(Unorm8);
            } else {   // (control only: the order before audit S2)
                unorm8 = plane(Unorm8);
                if (!ring) typed_step(1);
                proof = plane(ExactStore);
            }
            const uint64_t exact = proof & (w.first_unorm8_bit < 32 ? ~0ull : ~unorm8);
            const uint64_t by_class = volume_evidence_slots(w, floats, uints, exact);
            const uint64_t bad = volumes & ~exact & ~by_class;
            if (bad) {
                struct At { List* l; uint64_t gpu; const DescriptorHeap* heap; uint32_t entry; bool ring; } at{l, t.gpu, heap, t.entry, ring};
                count_bad_volume_slots(w, bad, [](const void* c, uint32_t slot) -> unsigned {
                    const At& a = *static_cast<const At*>(c);
                    return a.ring ? ring_volume_format(a.l, a.gpu, slot) : static_cast<uint8_t>(volume_formats_at(a.heap, a.entry + slot));
                }, &at);
                const uint32_t slot = w.first + std::countr_zero(bad);
                const unsigned format = ring ? ring_volume_format(l, t.gpu, slot)
                                             : static_cast<uint8_t>(volume_formats_at(heap, t.entry + slot));
                return refuse(TypedPacking, w.parameter, slot, format);
            }
            const uint32_t selected = uint32_t(_pext_u64(plane(Unorm10) & ~by_class, volumes));
            if (selected) gaps |= 32;
            bits |= selected << w.first_format_bit;
            if (w.first_unorm8_bit < 32) {
                // the console's 8-bit UNORM conversion is the PC Radeon's, measured (the same named assumption as RGB10A2)
                const uint32_t selected8 = uint32_t(_pext_u64(unorm8 & exact & ~by_class, volumes));
                if (selected8) gaps |= 32;
                bits |= selected8 << w.first_unorm8_bit;
            }
            if (by_class) {
                evidence_served = true;
                if (by_class & w.volume_floats & plane(UnormUav)) gaps |= 16;   // as a float store to UNORM in 2D
            }
        }
        const uint64_t unknown = w.slots() & ~(floats ^ uints);
        if (const uint64_t bad = view_class_mismatches(floats, uints, w.floats, w.uints, w.twins)) {
            const uint64_t slot = bad & (0 - bad);
            TypedRefusal why = TypedUnproven;
            if (!(unknown & slot)) {
                if (w.uavs & slot) why = (floats & slot) ? ((w.volumes & slot) ? TypedVolumeUint : TypedUavUint) : TypedUavFloat;
                else why = (floats & slot) ? TypedSrvUint : TypedSrvFloat;
            }
            // srvfix diagnostic (XL_D3D_DRED only, on the refusal path, at most 64 lines): the host view installed in the
            // refused slot, so that a class mismatch tells a layer-made stand-in (a null R32_UINT view, object 0) from a
            // title view of the other class
            if (g_dred_markers && why != TypedUnproven) {
                static std::atomic<int> said;
                if (said.fetch_add(1, std::memory_order_relaxed) < 64) {
                    const uint32_t at = w.first + std::countr_zero(slot);
                    const auto view = dred::bound_view(l, compute, w.parameter, at);
                    xl::log("d3d12_xs typed view: program %016llx root %u slot %u (%s): installed host view %s object %#llx "
                            "dimension %u format %u", key, w.parameter, at, kTypedReasons[why],
                            view.version ? "known:" : "unknown (windowed table or not tracked):",
                            (unsigned long long)view.object, view.dimension, view.format);
                }
            }
            return refuse(why, w.parameter, w.first + std::countr_zero(slot));
        }
        if (w.twins) {
            bits |= uint32_t(_pext_u64(floats, w.twins)) << w.first_bit;
            // the float arm on an sRGB or BC1-5 view: served and counted, refused by name with XL_UNEMULATED_CONVERT=refuse
            // (audit F4; the gap every float-declared load and every sample of such a view has too)
            if (floats & w.twins & plane(Decoded)) gaps |= 128;
        }
        if (!ring && (w.packed_atomics || w.r32_texels)) ++direct_exact;
        if (!ring && (volumes || w.packed_atomics || w.r32_texels || (g_convert_refuse && w.float_stores) ||
                      (required && !static_word(w.parameter, last)))) ++direct_words;
    }

    if (gaps && !conversion_ok(l, p, key, gaps)) return false;
    if (evidence_served) g_volume_evidence_served.fetch_add(1, std::memory_order_relaxed);
    if (title_null_used) g_title_null_served.fetch_add(1, std::memory_order_relaxed);
    if (direct_words) {
        if (const TypedRoom room = typed_checks_reserve(l->typed_checks, direct_words); room != TypedRoom::Ok)
            return refuse(room == TypedRoom::Full ? TypedCapacity : TypedCheckMemory);
        // Exact Texture2D proofs (descproof) take entries of the first block's ExactWords; counted like the words,
        // before anything is added, so a refused command leaves nothing in either table.
        TypedChecks& head = *l->typed_checks;
        if (direct_exact > TypedChecks::ExactWords::Capacity - head.exact_count)
            return refuse(TypedExactCapacity);
        if (direct_exact && !head.exact) {
            head.exact = pool_new<TypedChecks::ExactWords>();
            if (!head.exact) return refuse(TypedCheckMemory);
            ++g_exact_texture_lists;
        }
    }
    // Register fixed pixel d16 publication checks only after every other
    // gate and the typed-check reservations succeeded. The existing
    // submission check authenticates each touched direct entry again.
    if(!compute&&p->d16_count&&!d16_views_proven<false>(l,p)){
        static const uint16_t verdict=xsb::verdict("d16 graphics store has no proven compatible UINT buffer UAV bound");
        ++l->calls.standin_draws;
        g_skipped_by_verdict[verdict&511].fetch_add(1,std::memory_order_relaxed);
        return false;
    }
    if(direct_words){
        TypedChecks& head=*l->typed_checks;
        typed_step(2);   // (tests only)
        for (uint32_t i = 0; i < p->typed_view_words; ++i) {
            const auto& w = p->typed_views[i];
            const auto t = table(w.parameter);
            if ((heap->ring && !windows_direct(heap, t.gpu)) ||
                (!w.packed_slots() && !w.packed_atomics && !w.r32_texels && !(g_convert_refuse && w.float_stores) &&
                 (!(w.floats | w.uints | w.twins) ||
                  static_word(w.parameter, w.first + 63u - std::countl_zero(w.floats | w.uints | w.twins))))) continue;
            if (!(w.floats | w.uints | w.twins)) {
                // A float-store-only word (XL_UNEMULATED_CONVERT=refuse) outside its bound table was not counted above
                // (gaps 64): it gets no check word either, so the reserved room always suffices (capfix review).
                const uint32_t last = w.first + 63u - std::countl_zero(w.float_stores);
                if (!(bound & (1ull << w.parameter)) || t.span == UINT32_MAX || last >= t.span || t.entry >= heap->count ||
                    last >= heap->count - t.entry) continue;
            }
            const uint32_t first = t.entry + w.first;
            auto& word = typed_checks_word(l->typed_checks, heap, first, key);
            const uint64_t float_twins = w.twins ? _pdep_u64(bits >> w.first_bit, w.twins) : 0;
            if (const uint64_t volumes = w.packed_slots()) {
                const uint64_t packed = _pdep_u64(bits >> w.first_format_bit, volumes);
                const uint64_t packed8 = w.first_unorm8_bit < 32 ? _pdep_u64(bits >> w.first_unorm8_bit, volumes) : 0;
                // slots served by their evidence class need no packing proof at submission: their class is checked
                // there through the twin bits below (word.floats / word.uints), and a float one never turns UNORM
                // unnoticed under XL_UNEMULATED_CONVERT=refuse (no_unorm)
                const uint64_t proof = float_view_mask(heap, first, ExactStore);   // before Unorm8 (vol32 audit S2)
                const uint64_t unorm8 = float_view_mask(heap, first, Unorm8);
                const uint64_t by_class = volume_evidence_slots(w, float_view_mask(heap, first, TypedFloat),
                    float_view_mask(heap, first, TypedUint), proof & (w.first_unorm8_bit < 32 ? ~0ull : ~unorm8));
                // the selected slots keep their packing check even when this second read finds them served by class
                // (vol32 audit S1): the first pass gave selectors only outside its by_class, so without a concurrent
                // rewrite nothing changes; a slot rewritten in between now fails its check at submission instead of
                // running a selector on a view it was not chosen for
                const uint64_t recheck = g_test_recheck_mask ? ~by_class : ~0ull;   // (control: the code before audit S1)
                word.packed |= packed & recheck;
                word.packed8 |= packed8 & recheck;
                word.plain |= volumes & ~packed & ~packed8 & ~by_class;
                if (g_convert_refuse) word.no_unorm |= by_class & w.volume_floats;
            }
            if (w.packed_atomics || w.r32_texels) {
                if (!word.exact) {
                    head.exact->words[head.exact_count] = {};
                    word.exact = ++head.exact_count;
                }
                auto& exact = head.exact->words[word.exact - 1];
                exact.packed_atomics |= w.packed_atomics;
                exact.r32_srvs |= w.r32_texels & ~w.uavs;
                exact.r32_uavs |= w.r32_texels & w.uavs;
            }
            if (g_convert_refuse) word.no_unorm |= w.float_stores;
            word.floats |= w.floats | float_twins;
            word.uints |= w.uints | (w.twins & ~float_twins);
        }
    }
    if (p->channel_classes) {
        if (compute) {
            uint32_t value = bits;
            // XL_TEST_CLASS_FLIP=1 (xstest negative control only; translator 104 for compute): the dispatch selects the
            // wrong twin of every view (the submission checks keep the right classes)
            if (g_test_class_flip)
                for (uint32_t i = 0; i < p->typed_view_words; ++i)
                    if (const auto& w = p->typed_views[i]; w.twins) value ^= uint32_t(_pext_u64(~0ull, w.twins)) << w.first_bit;
            hs::constants(l, true, root->class_param, 1, &value, 0);
            g_channel_class_binds.fetch_add(1, std::memory_order_relaxed);
            if (bits) g_channel_class_float.fetch_add(1, std::memory_order_relaxed);
        } else {   // translator 106: twins of the pixel and vertex / mesh stages (one dword, a band each)
            uint32_t value = bits;
            // XL_TEST_CLASS_FLIP=1 (xstest negative control only): the draw selects the wrong twin of every view (the
            // submission checks keep the right classes)
            if (g_test_class_flip)
                for (uint32_t i = 0; i < p->typed_view_words; ++i)
                    if (const auto& w = p->typed_views[i]; w.twins) value ^= uint32_t(_pext_u64(~0ull, w.twins)) << w.first_bit;
            // through the host shadow (audit F1): a list cut replays it on the next host list
            if (g_test_class_direct) l->h->SetGraphicsRoot32BitConstant(root->class_param, value, 0);
            else hs::constants(l, false, root->class_param, 1, &value, 0);
            ++l->calls.channel_class_draws;   // (summed at Close, audit F8)
            if (bits) ++l->calls.channel_class_draws_float;
        }
    }
    if (p->typed_unresolved) typed_indexed_served(l, p, key, compute);   // (the last gate: this command is issued)
    return true;
}

bool typed_execute_check(const List* l) {
    // All admitted integer formats use the same shader store. A format requiring shader-side
    // conversion needs its own binding evidence and selector, as Unorm10 has below.
    // Every block of the recording: blocks fill in order, so the first empty one ends them. XL_TEST_TYPED_CHECK_FIRST_BLOCK=1
    // (control of xstest --typed-chain only) checks the first block alone: a rewrite in a later block goes unseen.
    static const bool first_block_only = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_TYPED_CHECK_FIRST_BLOCK", v, 4) && v[0] == L'1';
    }();
    for (const TypedChecks* checks = l->typed_checks; checks && checks->count;
         checks = first_block_only ? nullptr : checks->next)
    for (uint32_t i = 0; i < checks->count; ++i) {
        const auto& w = checks->words[i];
        uint64_t floats = float_view_mask(w.heap, w.first, TypedFloat);
        uint64_t uints = float_view_mask(w.heap, w.first, TypedUint);
        title_null_classes(float_view_mask(w.heap, w.first, TitleNull) & (w.floats | w.uints), w.floats, floats, uints);   // (srvfix)
        if (w.no_unorm && (w.no_unorm & float_view_mask(w.heap, w.first, UnormUav))) {
            if (g_typed_rewrites.fetch_add(1, std::memory_order_relaxed) < 16)
                xl::log("d3d12_xs typed view: program %016llx changed to an unemulated UNORM store before execution; command list left out", w.program);
            return false;
        }
        auto exact_views = [&](uint64_t mask, uint8_t format) {
            for (; mask; mask &= mask - 1) {
                const uint32_t entry = w.first + std::countr_zero(mask);
                if (descriptor_exact_texture_view(w.heap, entry, format)) continue;
                if (g_typed_rewrites.fetch_add(1, std::memory_order_relaxed) < 16)
                    xl::log("d3d12_xs typed view: program %016llx entry %u lost its exact Texture2D view proof; command list left out",
                            w.program, entry);
                return false;
            }
            return true;
        };
        if (w.exact) {
            const auto& exact = l->typed_checks->exact->words[w.exact - 1];   // (the exact block hangs on the first block)
            if (!exact_views(exact.packed_atomics, kPackedAtomicUav) || !exact_views(exact.r32_srvs, kR32UintSrv) ||
                !exact_views(exact.r32_uavs, kR32UintUav)) return false;
        }
        if (w.packed || w.plain || w.packed8) {
            const uint64_t exact = float_view_mask(w.heap, w.first, ExactStore);
            const uint64_t packed = float_view_mask(w.heap, w.first, Unorm10);
            const uint64_t packed8 = float_view_mask(w.heap, w.first, Unorm8);   // (vol32: its own selector)
            const uint64_t bad = ((w.packed | w.plain | w.packed8) & ~exact) | (w.packed & ~packed) |
                                 ((w.plain | w.packed8) & packed) | (w.packed8 & ~packed8) | ((w.plain | w.packed) & packed8);
            if (bad) {
                if (g_typed_rewrites.fetch_add(1, std::memory_order_relaxed) < 16)
                    xl::log("d3d12_xs typed view: program %016llx entry %u changed volume packing before execution; command list left out",
                            w.program, w.first + std::countr_zero(bad));
                return false;
            }
        }
        if (!view_class_mismatches(floats, uints, w.floats, w.uints)) continue;
        if (g_typed_rewrites.fetch_add(1, std::memory_order_relaxed) < 16)
            xl::log("d3d12_xs typed view: program %016llx entry %u changed channel class before execution; command list left out",
                    w.program, w.first);
        return false;
    }
    return true;
}

// Record the guest CBV prefix behind a refused table for a DRED investigation.
// This is recording-time evidence. The fallback table the GPU would see contains null views.
static void trace_refused_tables(List* l, const Pipeline* p, uint64_t missing) {
    if (!g_dred_markers || !l->dred_roots || !p->key || p->key != watch_program()) return;
    static std::atomic<unsigned> samples;
    if (samples.fetch_add(1, std::memory_order_relaxed) >= 4) return;
    xl::log("d3d12_xs DRED refused program %016llx frame %llu, missing view tables %llx", p->key,
            counters.frames.load(), missing);
    const auto* reflection = static_cast<const Reflection*>(p->dred_reflection);
    if (!reflection) return;
    for (const auto& b : reflection->bindings) {
        if (b.root_type != 3 || b.cls != 0 || b.kind != 11 || b.root_param >= 64) continue;
        const auto title = roots(l).args[b.root_param].title;
        auto* heap = title ? heap_of(title) : nullptr;
        if (!heap || !heap->tag_gen || b.table_index >= heap->count - heap_index(heap, title)) continue;
        uint32_t w[4];
        memcpy(w, reinterpret_cast<const void*>(title + uint64_t(b.table_index) * 32), sizeof w);
        if (!native_cbv(w)) continue;
        const auto cbv = cbv_value(w);
        if (cbv.size <= D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT) continue;
        const void* addr = reinterpret_cast<const void*>(cbv.address - D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE);
        xl_mem_info region{};
        SIZE_T read = 0;
        if (xl_mem_query(addr, &region) && region.here &&
            ReadProcessMemory(GetCurrentProcess(), addr, w, sizeof w, &read) && read == sizeof w)
            xl::log("d3d12_xs DRED recording-time guest CBV root %u slot %u prefix %08x %08x %08x %08x",
                    b.root_param, b.table_index, w[0], w[1], w[2], w[3]);
    }
}
bool failed_table_verdict(List* l, bool compute) {
    static const uint16_t verdict = xsb::verdict("descriptor table unavailable at bind");
    if (compute) ++g_compute_table_refusals;
    ++l->calls.standin_draws;
    ++g_skipped_by_verdict[verdict & 511];
    return true;
}

static std::atomic<uint64_t> g_raw_alias_binds, g_raw_alias_refused, g_raw_alias_multi, g_raw_alias_restored,
    g_raw_alias_srv_mismatch;
static std::atomic<uint64_t> g_raw_uav_refusals[unsigned(RawUav::Count)];
static const char* const kRawUavReason[] = {nullptr, nullptr, "unbacked or empty", "not on 4 bytes",
    "counter cannot be preserved", "extent outside the view or raw limits", "unsupported typed format",
    "stale or unresolved buffer UAV identity", "volatile direct table", "table revision changed", "alias or ring capacity"};
static_assert(_countof(kRawUavReason) == unsigned(RawUav::Count));

static uint16_t raw_uav_refusal(List* l, const Pipeline* p, uint16_t verdict, RawUav reason, uint32_t param, uint32_t slot) {
    if (g_raw_uav_refusals[unsigned(reason)].fetch_add(1, std::memory_order_relaxed) < 4) {
        const auto& t = l->compute_tables[param];
        const auto* heap = l->view_heap;
        const bool in_table = heap && t.gpu && slot < t.span && t.entry < heap->count && slot < heap->count - t.entry;
        const auto view = g_dred_markers && in_table
                              ? dred::read(windows_cpu_of(heap, t.gpu + uint64_t(slot) * heap->host_increment))
                              : dred::View{};
        xl::log("d3d12_xs raw UAV refusal: program %016llx root %u slot %u entry %u: %s (span %u, view kind %u format %u "
                "backed %u title address %#llx first %llu elements %u stride %u)",
                p->key, param, slot, t.entry + slot, kRawUavReason[unsigned(reason)], t.span,
                view.kind, view.format, unsigned(view.object != 0), view.title_bytes_at, view.first, view.elements, view.stride);
    }
    return verdict;
}
// XL_RAW_ALIAS_MULTI=0: the order before 2026-12-02: only a program with exactly one raw UAV in its view tables is
// checked; programs with several run with whatever host views their entries hold. Control of xstest --raw-outputs.
static bool raw_alias_multi() {
    static const bool on = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_RAW_ALIAS_MULTI", v, 8) && v[0] == L'0');
    }();
    return on;
}
// XL_RAW_ALIAS_LIMIT=4 (control only, finalpic): at most four raw UAV aliases per table, the capacity before
// 2026-12-06 (xstest --raw-outputs case 11a must FAIL with it). Unset: kRawAliasesPerTable (xs.h).
unsigned raw_alias_limit() {
    static const unsigned limit = [] {
        wchar_t v[8];
        const bool old = GetEnvironmentVariableW(L"XL_RAW_ALIAS_LIMIT", v, 8) && v[0] == L'4' && !v[1];
        if (old) xl::log("d3d12_xs: XL_RAW_ALIAS_LIMIT=4 (control only): at most four raw UAV aliases per table");
        return old ? 4u : kRawAliasesPerTable;
    }();
    return limit;
}
static void bind_compute_table(List* l, uint32_t param, uint64_t gpu) {
    hs::table(l, true, param, gpu);
    if (g_dred_markers) {
        auto& arg = roots(l).args[param];
        arg.host = windows_cpu_of(l->view_heap, gpu);   // (heap windows: the window the copy or table is in)
        arg.entries = l->compute_tables[param].span;
    }
}
// Raw UAVs of a compute program whose table entries hold typed R32_UINT or structured host views (the title binds such
// views where the program reads bytes: compute d639cccd115c67e0 binds two structured views and an R32_UINT view to
// three of its four raw outputs) are bound as their raw aliases (xs_alias.cpp): each table that needs any is bound
// again as one bind-ring copy with all of its aliases (up to kRawAliasesPerTable), and bound back as the title bound it
// when a later program needs none or other ones. Programs without raw UAVs in view tables, on lists that bound no
// alias, never come here. Returns 0, or the verdict of the refusal. Exact or refused: an entry whose view has no raw
// form, a table that changed since its bind, or a full ring refuse the dispatch. A volatile direct table's copy
// carries a proof checked again before each submission.
static bool raw_alias_signature_span() {
    static const bool on = [] {
        wchar_t v[4];
        const bool set = GetEnvironmentVariableW(L"XL_RAW_ALIAS_SIGNATURE_SPAN", v, 4) && v[0] == L'1';
        if (set) xl::log("d3d12_xs: XL_RAW_ALIAS_SIGNATURE_SPAN=1 (control only): raw alias tables compared with the signature's read span");
        return set;
    }();
    return on;
}
static uint32_t program_table_need(const Pipeline* p, const RootSignature* root, unsigned param, bool* wide = nullptr);
static uint16_t raw_uav_tables(List* l, const Pipeline* p) {
    static const uint16_t no_check = xsb::verdict("raw UAV entries cannot be checked (no view heap, alias bookkeeping failed, slot past its table)");
    static const uint16_t no_raw = xsb::verdict("raw UAV entry holds a typed or structured view with no dword form (not on 4 bytes, typed with a counter)");
    static const uint16_t unstable = xsb::verdict("raw UAV aliases need a bind-ring copy of an unchanged table");
    static const uint16_t short_table = xsb::verdict("raw UAV alias table is shorter than its program reads");
    static const uint16_t too_many = xsb::verdict("more than five raw UAV aliases in one table");
    uint8_t params[8];
    uint64_t keys[8];
    uint32_t n = 0;
    uint64_t unproven_originals = 0;
    uint16_t unproven_slot[64];
    DescriptorHeap* heap = l->view_heap;
    const auto restore_alias = [l](uint32_t param) {
        bind_compute_table(l, param, l->compute_tables[param].gpu);
        l->alias_params &= ~(1ull << param);
        ++g_raw_alias_restored;
    };
    if (p->raw_uav_count && (p->raw_uav_count == 1 || raw_alias_multi())) {
        if (!heap || heap->alias_failed) {
            const uint32_t key = p->raw_uavs[0];
            return raw_uav_refusal(l, p, no_check, heap ? RawUav::Capacity : RawUav::Unbacked, key >> 16, key & 0xffff);
        }
        {
            uint32_t in_key = 0;
            for (uint32_t k = 0; k < p->raw_uav_count; ++k) {
                const uint32_t param = p->raw_uavs[k] >> 16, slot = p->raw_uavs[k] & 0xffff;
                const auto& t = l->compute_tables[param];
                if (slot >= t.span || t.entry >= heap->count || slot >= heap->count - t.entry)
                    return raw_uav_refusal(l, p, no_check, RawUav::Extent, param, slot);
                const bool first = !k || (p->raw_uavs[k - 1] >> 16) != param;
                if (first && heap->ring && !windows_direct(heap, t.gpu) && ring_revision(heap, t.entry, t.span) != t.revision) {
                    if (l->alias_params & (1ull << param)) restore_alias(param);
                    return raw_uav_refusal(l, p, unstable, RawUav::Revision, param, slot);
                }
                const RawUav kind = alias_lookup(heap, t.entry + slot, nullptr);
                if (kind == RawUav::Original) {
                    if (!(unproven_originals & (1ull << param)) &&
                        !buffer_uav_publication(descriptor_publication(heap, t.entry + slot))) {
                        unproven_slot[param] = uint16_t(slot);
                        unproven_originals |= 1ull << param;
                    }
                    continue;
                }
                if (kind != RawUav::Alias) return raw_uav_refusal(l, p, no_raw, kind, param, slot);
                if (!n || params[n - 1] != param) {
                    params[n] = uint8_t(param);
                    keys[n++] = 0;
                    in_key = 0;
                }
                // (finalpic) up to raw_alias_limit() slots below kRingMaxTable in one key (xs.h raw_alias_add); a
                // slot past kRingMaxTable cannot be a ring copy's anyway (ring_table refuses such spans)
                if (in_key == raw_alias_limit() || slot >= kRingMaxTable)
                    return raw_uav_refusal(l, p, too_many, RawUav::Capacity, param, slot);
                keys[n - 1] = raw_alias_add(keys[n - 1], slot);   // raw_uavs ascend: the key is canonical
                ++in_key;
            }
        }
    }
    // Tables aliased for an earlier program: kept when this one needs the same aliases, else bound as the title did.
    uint64_t restore = l->alias_params;
    for (uint32_t i = 0; i < n; ++i)
        if (l->compute_tables[params[i]].aliases == keys[i]) restore &= ~(1ull << params[i]);
    for (uint64_t rest = restore; rest; rest &= rest - 1) {
        unsigned long old;
        _BitScanForward64(&old, rest);
        restore_alias(old);
    }
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t param = params[i];
        const uint32_t slot = raw_alias_slot(keys[i], 0);
        const bool kept = (l->alias_params & (1ull << param)) != 0;
        auto& t = l->compute_tables[param];
        if (!heap->ring || ring_revision(heap, t.entry, t.span) != t.revision) {
            if (kept) restore_alias(param);
            return raw_uav_refusal(l, p, unstable, heap->ring ? RawUav::Revision : RawUav::Capacity, param, slot);
        }
        const auto* root = l->root_compute;
        // eitaint (audit S1 of eifix): the copy holds the table's span; what THIS program reads of it decides (a span
        // cut at the heap's end is shorter than the signature's read span, and before, every raw-alias program on it was
        // left out whole). XL_RAW_ALIAS_SIGNATURE_SPAN=1 (control of xstest --ring case 9c only): the signature's span.
        const uint32_t need = raw_alias_signature_span() ? (root && root->read_span && param < root->params
                                                                ? root->read_span[param].load(std::memory_order_relaxed) : 0)
                                                         : program_table_need(p, root, param);
        if (need > t.span)
            return raw_uav_refusal(l, p, short_table, RawUav::Extent, param, slot);
        if (kept && !t.alias_proof) continue;
        const bool direct = windows_direct(heap, t.gpu);   // (heap windows: any window's direct part; one window: below the ring)
        const bool checked = direct && root && !(root->static_view_tables & (1ull << param));
        if (checked && (unproven_originals & (1ull << param))) {
            static const uint16_t wrong_view = xsb::verdict("volatile raw UAV alias table has an unproven raw UAV entry");
            return raw_uav_refusal(l, p, wrong_view, RawUav::Identity, param, unproven_slot[param]);
        }
        if (checked && p->dred_reflection) {
            const auto& bindings = static_cast<const Reflection*>(p->dred_reflection)->bindings;
            for (const auto& b : bindings) {
                if (b.root_type != 3 || b.root_param != param || b.cls != 0 || b.kind != 11 || b.table_index >= t.span)
                    continue;
                if (!buffer_uav_publication(descriptor_publication(heap, t.entry + b.table_index))) continue;
                static const uint16_t wrong_srv = xsb::verdict("volatile raw UAV alias table has a buffer UAV at a raw SRV slot");
                if (g_raw_alias_srv_mismatch.fetch_add(1, std::memory_order_relaxed) < 8)
                    xl::log("d3d12_xs: volatile raw UAV alias table of program %016llx root %u raw SRV slot %u holds a buffer UAV",
                            p->key, param, b.table_index);
                return wrong_srv;
            }
        }
        if (kept) continue;   // bound with these aliases already
        if (direct) {
            if (!root || (checked && !heap->tag_gen))
                return raw_uav_refusal(l, p, unstable, RawUav::Volatile, param, slot);
            const uint32_t span = checked ? t.span : (std::min)(t.span, root->table_span[param]);
            for (unsigned a = 0; a < raw_alias_count(keys[i]); ++a)
                if (raw_alias_slot(keys[i], a) >= span)
                    return raw_uav_refusal(l, p, unstable, RawUav::Extent, param, raw_alias_slot(keys[i], a));
        }
        uint64_t gpu;
        t.alias_proof = nullptr;
        // the copy goes into the ring of the window the list has bound (heap windows; one window: `h`)
        if (!ring_table(l, heap, t.entry, t.span, &gpu, nullptr, keys[i], t.revision, windows_alias_window(l),
                        checked ? &t.alias_proof : nullptr)) {
            const RawUav why = ring_revision(heap, t.entry, t.span) == t.revision ? RawUav::Capacity : RawUav::Revision;
            return raw_uav_refusal(l, p, unstable, why, param, slot);
        }
        bind_compute_table(l, param, gpu);
        t.aliases = keys[i];
        l->alias_params |= 1ull << param;
        ++g_raw_alias_binds;
        if (p->raw_uav_count > 1) ++g_raw_alias_multi;
    }
    return 0;
}

// A slot of a compute table that raw_uav_tables bound as a copy with that slot's raw alias (the host entry is not the
// title's view there).
static bool alias_bound(const List* l, uint32_t param, uint32_t slot) {
    if (param >= 64 || !(l->alias_params >> param & 1)) return false;
    const uint64_t key = l->compute_tables[param].aliases;
    for (unsigned a = 0; a < raw_alias_count(key); ++a)
        if (raw_alias_slot(key, a) == slot) return true;
    return false;
}

// ---- d16 stores of an unknown channel type (translator Binding::d16_uint_view) -----------------------------------
// R16_UINT, R32_UINT and RGBA16_UINT represent every unsigned half. R8_UINT requires proof that X fits.
// The identity tag proves the host view at
// recording. Direct views stay volatile and are checked again at submission. Ring views are immutable snapshots
// of the bind for this recording (xs_ring.cpp).
enum D16Result : uint8_t { D16Root, D16Unbound, D16Stale, D16Outside, D16Format, D16Backing, D16Identity, D16Capacity, D16Ring, D16Ready };
static const char* const kD16Why[] = {"another root signature", "table not bound", "ring copy older than a write",
                                      "entry outside the bound table", "incompatible UINT buffer UAV or unproven R8_UINT value range",
                                      "no backed UINT buffer UAV", "stale or unresolved buffer UAV identity",
                                      "recording has too many volatile d16 entries", "graphics ring has no immutable UINT publication proof", "proven"};
static std::atomic<uint64_t> g_d16_proven, g_d16_refused[D16Ready], g_d16_exec_checked, g_d16_exec_rewritten,
    g_d16_exec_lost, g_d16_diag_full;

// Use the existing DRED view metadata for opt-in title diagnostics. Aggregate by program, format and outcome so
// common dispatches never write a line apiece. A view kind of zero means metadata was unavailable.
struct D16Diagnostic {
    uint64_t program, count;
    uint32_t format, kind;
    D16Result result;
    bool backed;
};
static SRWLOCK g_d16_diag_lock = SRWLOCK_INIT;
static D16Diagnostic g_d16_diagnostics[256];
static size_t g_d16_diag_count;

static uint64_t d16_program_key(const Pipeline* p){return p->compute?p->key:p->graphics_key;}
static void d16_diagnostic(const Pipeline* p, SIZE_T handle, D16Result result) {
    const auto view = handle ? dred::read(handle) : dred::View{};
    AcquireSRWLockExclusive(&g_d16_diag_lock);
    size_t i = 0;
    for (; i < g_d16_diag_count; ++i) {
        auto& row = g_d16_diagnostics[i];
        if (row.program == d16_program_key(p) && row.format == view.format && row.kind == view.kind && row.result == result &&
            row.backed == bool(view.object)) {
            ++row.count;
            break;
        }
    }
    if (i == g_d16_diag_count) {
        if (i < _countof(g_d16_diagnostics)) {
            g_d16_diagnostics[i] = {d16_program_key(p), 1, view.format, view.kind, result, bool(view.object)};
            ++g_d16_diag_count;
        } else {
            ++g_d16_diag_full;
        }
    }
    ReleaseSRWLockExclusive(&g_d16_diag_lock);
}

// Per d16 program, always on (the world run's numbers, 2026-12-03 audit U3: program 2aab0283b6ad1e0a's accepted against
// skipped dispatches): dispatches proven, skipped by reason, and entries found changed at execution (their list is left
// out whole). 64 programs (the title has 3); further ones counted in g_d16_programs_full. Lock-free: a key is claimed
// once by compare-exchange, the counters are relaxed adds.
struct D16Program {
    std::atomic<uint64_t> key, accepted, lost, refused[D16Ready];
};
static D16Program g_d16_programs[64];
static std::atomic<uint64_t> g_d16_programs_full;
static D16Program* d16_program(uint64_t key) {
    if (!key) return nullptr;
    for (auto& row : g_d16_programs) {
        uint64_t k = row.key.load(std::memory_order_acquire);
        if (!k && row.key.compare_exchange_strong(k, key, std::memory_order_acq_rel)) return &row;
        if (k == key) return &row;
    }
    g_d16_programs_full.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}
static bool d16_refuse(const Pipeline* p, D16Result why, uint32_t entry = 0, SIZE_T handle = 0) {
    if (D16Program* row = d16_program(d16_program_key(p))) row->refused[why].fetch_add(1, std::memory_order_relaxed);
    if (g_d16_refused[why].fetch_add(1, std::memory_order_relaxed) < 4) {
        const auto view = g_dred_markers && handle ? dred::read(handle) : dred::View{};
        xl::log("d3d12_xs: d16 store of program %016llx left out: %s (entry %u, format %u, backed %u, title address %#llx)",
                d16_program_key(p), kD16Why[why], entry, view.format, unsigned(view.object != 0), view.title_bytes_at);
    }
    if (g_dred_markers) d16_diagnostic(p, handle, why);
    return false;
}

template<bool Compute> static bool d16_views_proven(List* l, const Pipeline* p) {
    DescriptorHeap* heap = l->view_heap;
    const auto* root=Compute?l->root_compute:l->root_graphics;
    if (!heap || !heap->tag_gen || !root || root->key != p->d16_root_key)
        return d16_refuse(p, D16Root);
    uint32_t n = l->d16_checks, pending_count = 0;
    List::D16Check pending[Pipeline::kD16Max];
    D16Checks* overflow = l->d16_overflow;
    SIZE_T first_handle = 0;
    for (uint32_t i = 0; i < p->d16_count; ++i) {
        const uint32_t param = p->d16_param[i], slot = p->d16_slot[i];
        const uint64_t bound=Compute?l->compute_view_tables_bound:l->graphics_view_tables_bound;
        if (!(bound & (1ull << param))) return d16_refuse(p, D16Unbound);
        const auto& ct=l->compute_tables[param];
        const auto t=Compute?List::GraphicsTable{ct.gpu,ct.entry,ct.span}:l->graphics_tables[param];
        const bool ring = heap->ring && !windows_direct(heap, t.gpu);   // (heap windows: any window's direct part)
        const uint32_t extent = heap->count;   // (a direct table lies wholly in the window it was bound in)
        if ((!Compute&&t.span==UINT32_MAX) || slot >= t.span || t.entry >= extent || slot >= extent - t.entry ||
            (Compute&&alias_bound(l, param, slot)))
            return d16_refuse(p, D16Outside, t.entry + slot);
        const uint32_t entry = t.entry + slot;
        const SIZE_T handle = windows_cpu_of(heap, t.gpu + uint64_t(slot) * heap->host_increment);
        if constexpr(Compute){
            if (ring && ring_revision(heap, t.entry, t.span) != ct.revision)
                return d16_refuse(p, D16Stale, entry, handle);
        }else{
            // Ring copies do not currently retain the d16 buffer identity
            // publication. Never use the live title slot to prove a snapshot.
            if(ring)return d16_refuse(p,D16Ring,entry,handle);
        }
        const uint32_t need = (p->d16_r32 >> i) & 1u ? 2u : (p->d16_fits_uint8 >> i) & 1u;
        if (descriptor_d16_uint_bits(heap, entry) < d16_need_bits(need)) {
            const RawUav view = alias_lookup(heap, entry, nullptr);
            const D16Result why = view == RawUav::Identity ? D16Identity :
                                  view == RawUav::Unbacked || view == RawUav::Extent ? D16Backing : D16Format;
            return d16_refuse(p, why, entry, handle);
        }
        if (!i) first_handle = handle;
        if (ring) continue;
        const List::D16Check check{heap, entry, need, descriptor_publication(heap,entry), d16_program_key(p)};
        auto seen = [&](const List::D16Check* checks, uint32_t count) {
            for (uint32_t k = 0; k < count; ++k)
                if (checks[k].heap == heap && checks[k].entry == entry && checks[k].need == need) return true;
            return false;
        };
        if ((overflow ? overflow->slot(check) != 0 : seen(l->d16_check, n)) || seen(pending, pending_count)) continue;
        if (n + pending_count == D16Checks::Capacity) return d16_refuse(p, D16Capacity, entry, handle);
        pending[pending_count++] = check;
    }
    // Publish only the checks of a dispatch that will actually be recorded.
    if (!overflow && n + pending_count > _countof(l->d16_check)) {
        overflow = pool_new<D16Checks>();
        if (!overflow) return d16_refuse(p, D16Capacity);
        for (uint32_t i = 0; i < n; ++i) overflow->add(i, l->d16_check[i]);
        l->d16_overflow = overflow;
        ++g_d16_overflow_lists;
    }
    if (overflow) {
        if (n <= _countof(l->d16_check) && n + pending_count > _countof(l->d16_check)) ++g_d16_overflow_recordings;
        for (uint32_t i = 0; i < pending_count; ++i) overflow->add(n++, pending[i]);
    } else {
        for (uint32_t i = 0; i < pending_count; ++i) l->d16_check[n++] = pending[i];
    }
    l->d16_checks = n;
    g_d16_proven.fetch_add(1, std::memory_order_relaxed);
    if (D16Program* row = d16_program(d16_program_key(p))) row->accepted.fetch_add(1, std::memory_order_relaxed);
    if (g_dred_markers) d16_diagnostic(p, first_handle, D16Ready);
    return true;
}

bool d16_execute_check(const List* l) {
    bool proven = true;
    const auto* checks = l->d16_overflow ? l->d16_overflow->entries : l->d16_check;
    for (uint32_t i = 0; i < l->d16_checks; ++i) {
        const List::D16Check& c = checks[i];
        g_d16_exec_checked.fetch_add(1, std::memory_order_relaxed);
        if (descriptor_publication(c.heap,c.entry) != c.gen) g_d16_exec_rewritten.fetch_add(1, std::memory_order_relaxed);
        if (descriptor_d16_uint_bits(c.heap, c.entry) >= d16_need_bits(c.need)) continue;
        proven = false;
        if (D16Program* row = d16_program(c.program)) row->lost.fetch_add(1, std::memory_order_relaxed);
        if (g_d16_exec_lost.fetch_add(1, std::memory_order_relaxed) < 8)
            xl::log("d3d12_xs: d16 store entry %u (program %016llx) changed type before execution; command list left out",
                    c.entry, (unsigned long long)c.program);
    }
    return proven;
}

// Translator 66 (hdrprod): a compute table must have been bound at least as long as the program reads it. The title binds
// generic root signatures (the HDR producer e7c9a221c8ed1615 runs under the mip chain's root 6ea7c688d1520842, whose
// root 1 declares 10 entries; the program reads 23: the console reads a table by its base address, and our derived
// tables are covering, so that is the title's own and exact). A table's span is max(declared, read by every built
// program of the signature) (host_table); a bind recorded before this program was built and widened the signature has a
// shorter span, and the entries past it were not made current: descriptor identities (descriptor_sync), the bind
// ring's copy, the channel and d16 evidence. Such a dispatch is left out, by name and counted (it can only happen in
// the recording during which the program became ready). descriptor_sync skips unknown and unbounded spans.
static constexpr bool covers_compute_views(uint32_t span, uint32_t need) {
    return !need || (span != UINT32_MAX && span >= need);
}
static_assert(covers_compute_views(23, 23) && !covers_compute_views(22, 23));
static_assert(!covers_compute_views(0, 23) && !covers_compute_views(UINT32_MAX, 23));
static std::atomic<uint64_t> g_table_extent_short, g_table_heap_end_short, g_table_extent_wide;
// What a dispatch of `p` reads of the view table at `param` (entries): its own extent (by rank, xs.h view_extent), or for
// a program with more than kExtentTables view tables, past them, the signature's read span (`*wide`). eitaint (audit
// S1/S3 of eifix): table_extent_bound and raw_uav_tables compare with this, not with the signature's read span.
static uint32_t program_table_need(const Pipeline* p, const RootSignature* root, unsigned param, bool* wide) {
    const unsigned rank = (unsigned)std::popcount(p->required_view_tables & ((1ull << param) - 1));
    if (wide) *wide = rank >= Pipeline::kExtentTables;
    if (rank < Pipeline::kExtentTables) return p->view_extent[rank];
    return root && root->read_span && param < root->params ? root->read_span[param].load(std::memory_order_relaxed) : 0;
}
static bool table_extent_bound(List* l, const Pipeline* p) {
    const RootSignature* root = l->root_compute;
    for (uint64_t m = p->required_view_tables; m; m &= m - 1) {
        const unsigned param = (unsigned)std::countr_zero(m);
        bool wide = false;
        const uint32_t need = program_table_need(p, root, param, &wide);
        const uint32_t span = l->compute_tables[param].span;
        if (covers_compute_views(span, need)) continue;
        static const uint16_t verdict = xsb::verdict("compute table bound shorter than its program reads (bound before the program was built)");
        // (eiroot: a span cut at the heap's end, host_table.) Named by what the program reads (audit N1 of eifix: before,
        // by entry + span == count, which also named a table bound before the program was built that ends there):
        // entries past the end of the title's heap do not exist.
        const auto& t = l->compute_tables[param];
        if (l->view_heap && need && t.entry < l->view_heap->count && need > l->view_heap->count - t.entry) {
            static const uint16_t past_end = xsb::verdict("compute program reads its table past the end of the title's descriptor heap");
            ++g_table_heap_end_short;
            l->calls.standin_draws++;
            g_skipped_by_verdict[past_end & 511].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        static const uint16_t wide_verdict =
            xsb::verdict("compute table bound shorter than the signature's read span (a program of more than 8 view tables)");
        if (wide) ++g_table_extent_wide;
        if (g_table_extent_short.fetch_add(1, std::memory_order_relaxed) < 8)
            xl::log("d3d12_xs: compute program %016llx left out: root %u bound with %u entries, the program reads %u%s",
                    p->key, param, span, need, wide ? " (the signature's read span: more than 8 view tables)" : "");
        l->calls.standin_draws++;
        g_skipped_by_verdict[(wide ? wide_verdict : verdict) & 511].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}
uint64_t table_extent_short_count() { return g_table_extent_short.load(); }

static bool allow_compute_views(List* l) {
    const Pipeline* p = l->compute_pipeline;
    if (l->failed_tables[1]) return !failed_table_verdict(l, true);
    if (!root_views_ok(l, true)) return false;
    if (!p) return true;
    if (p->base) p = p->base;
    const uint64_t missing = p->required_view_tables & ~l->compute_view_tables_bound;
    if (missing) {
        trace_refused_tables(l, p, missing);
        static const uint16_t verdict = xsb::verdict("compute requires a view table the list could not bind");
        if (g_compute_table_refusals.fetch_add(1, std::memory_order_relaxed) < 8)
            xl::log("d3d12_xs: skipped compute program %016llx, unavailable view table mask %llx", p->key, missing);
        l->calls.standin_draws++;
        g_skipped_by_verdict[verdict & 511].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!table_extent_bound(l, p)) return false;
    if (p->raw_uav_count || l->alias_params) {
        if (const uint16_t refusal = raw_uav_tables(l, p)) {
            if (g_raw_alias_refused.fetch_add(1, std::memory_order_relaxed) < 8)
                xl::log("d3d12_xs: skipped compute program %016llx: %s", p->key, xsb::verdict_text(refusal));
            ++l->calls.standin_draws;
            ++g_skipped_by_verdict[refusal & 511];
            return false;
        }
    }
    if (p->float_input_slots || p->float_output_slots) {
        const unsigned param = p->float_input_param;
        const auto& t = l->compute_tables[param];
        auto* heap = l->view_heap;
        uint64_t proven = t.float_inputs, outputs = t.float_outputs;
        const bool direct = heap && (!heap->ring || windows_direct(heap, t.gpu));   // (heap windows: any window's direct part)
        if (direct) {
            proven = outputs = 0;
            if (l->root_compute && (l->root_compute->static_view_tables & (1ull << param))) {
                const auto span = (std::min)(t.span, l->root_compute->table_span[param]);
                const uint64_t extent = span >= 64 ? ~0ull : (1ull << span) - 1;
                proven = float_view_mask(heap, t.entry) & extent;
                if (p->float_output_slots) outputs = float_view_mask(heap, t.entry, true) & extent;
            }
        }
        if ((p->float_input_slots & ~proven) || (p->float_output_slots & ~outputs)) {
            if (g_dred_markers && g_float_input_refused.load(std::memory_order_relaxed) < 16) {
                xl::log("d3d12_xs DRED conditional views %016llx root %u %s entry %u span %u declared %u static %u: inputs %llx/%llx volumes %llx/%llx",
                        p->key, param, direct ? "direct" : "ring", t.entry, t.span,
                        l->root_compute && param < l->root_compute->params ? l->root_compute->table_span[param] : 0,
                        unsigned(l->root_compute && (l->root_compute->static_view_tables & (1ull << param))),
                        proven, p->float_input_slots, outputs, p->float_output_slots);
                const auto& arg = roots(l).args[param];
                if (arg.host && arg.entries) {
                    if (p->key && p->key == watch_program()) {
                        Binding cb{}; cb.root_param = uint8_t(param); cb.kind = 11;
                        sample_watched_cbv(p->key, cb, dred::read(arg.host));
                    }
                    for (unsigned i = 0; i < 64 && i < arg.entries; ++i) {
                        if (!((p->float_input_slots | p->float_output_slots) & (1ull << i))) continue;
                        const auto v = dred::read(arg.host + SIZE_T(i) * g_host.increment[0]);
                        xl::log("d3d12_xs DRED conditional slot %u: kind %u dimension %u format %u backing %p", i, v.kind, v.dimension, v.format, (void*)v.object);
                    }
                }
            }
            static const uint16_t verdict = xsb::verdict("conditional texture load needs a stable float-channel Texture2D SRV");
            ++g_float_input_refused;
            ++l->calls.standin_draws;
            static const uint16_t volume = xsb::verdict("LDS depth and volume store need stable float Texture2D SRV and Texture3D UAV");
            ++g_skipped_by_verdict[(p->float_output_slots ? volume : verdict) & 511];
            return false;
        }
        ++g_float_input_served;
    }
    return true;
}

static bool allow_d16_views(List* l) {
    const Pipeline* p = l->compute_pipeline;
    if (!p || !p->d16_count || d16_views_proven<true>(l, p)) return true;
    static const uint16_t verdict = xsb::verdict("d16 store has no proven compatible UINT buffer UAV bound");
    l->calls.standin_draws++;
    g_skipped_by_verdict[verdict & 511].fetch_add(1, std::memory_order_relaxed);
    return false;
}

template<bool profile>
static void D3DAPI dispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z) {
    List* l = L(list);
    TaintGuard taint(l, true);   // (eitaint: a leave-out taints what its program writes)
    trace_raw_arguments(l);
    if (l->compute != kRun) {
        if (l->compute == kSkipPending) {
            l->calls.pending_draws++;
        } else {
            l->calls.standin_draws++;
            g_skipped_by_verdict[list_skip_verdict(l->compute, l->compute_verdict) & 511].fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    windows_ready(l, true);   // (heap windows first: the d16 proof reads the tables' window handles)
    if (!allow_compute_views(l) || !bind_global_window(l, true) || !allow_d16_views(l)) return;
    if (!typed_views_ok(l, true)) return;   // (the last gate: audit S3)
    if (l->alias_params) ring_use_aliases(l);
    taint.ran = true;
    l->calls.dispatches++;
    l->calls.dispatches_zero_root += l->root_zero_compute;
    l->calls.dispatches_null_read += l->root_zero_compute && l->root_memo[1] == kRootMemoNullRead;
    work(l);
    uint32_t sample;
    if constexpr (profile) sample = timing_program_begin(l, true, x, y, z);
    if (g_dred_markers) {
        dred_marker(l, true, x, y, z);
    }
    l->h->Dispatch(x, y, z);
    if constexpr (profile) timing_program_end(l, sample);
}

// DispatchX: a dispatch with the console's launch flags. Only one flag changes what runs: USE_THREAD_DIMENSIONS gives
// thread counts instead of group counts (groups = counts / the program's group size, rounded up; the console GPU masks
// the partial group's extra threads, which our translations do with their own bounds where the title relies on it).
// The rest steer the console GPU's wave launcher and caches (start at 0, out-of-order launch, wave32, volatile L1
// lines): the host has no equivalent and needs none for the result. Ordered append (GDS ordered counters) has no
// host equivalent: counted and said once.
static std::atomic<uint64_t> g_dispatch_x, g_dispatch_x_threads, g_dispatch_x_ordered, g_dispatch_x_no_size;
template<bool profile>
static void D3DAPI dispatch_x(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z, D3D12XBOX_DISPATCH_FLAGS flags) {
    List* l = L(list);
    g_dispatch_x.fetch_add(1, std::memory_order_relaxed);
    if (flags & D3D12XBOX_DISPATCH_FLAG_ENABLE_ORDERED_APPEND) {
        if (g_dispatch_x_ordered.fetch_add(1, std::memory_order_relaxed) == 0) {
            xl::log("TODO d3d12_xs: DispatchX with ordered append (flags %#x): the host has no ordered GDS counters; "
                    "dispatched without", (unsigned)flags);
        }
    }
    if (flags & D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS) {
        g_dispatch_x_threads.fetch_add(1, std::memory_order_relaxed);
        const Pipeline* p = l->compute_pipeline;
        if (p && p->base) {
            p = p->base;
        }
        if (l->compute == kRun && (!p || !p->threads[0] || !p->threads[1] || !p->threads[2])) {
            // A pipeline that runs has its size (the builder writes it before Ready): not reached; counted if it is.
            g_dispatch_x_no_size.fetch_add(1, std::memory_order_relaxed);
            l->calls.standin_draws++;
            taint_after(l, true, false);   // (eitaint, audit S6: a leave-out before dispatch's own guard)
            return;
        }
        if (p && p->threads[0]) {
            x = (UINT)(((uint64_t)x + p->threads[0] - 1) / p->threads[0]);
            y = (UINT)(((uint64_t)y + p->threads[1] - 1) / p->threads[1]);
            z = (UINT)(((uint64_t)z + p->threads[2] - 1) / p->threads[2]);
        }
    }
    dispatch<profile>(list, x, y, z);
}

// A buffer that is a range of a block's, a pool's or a page home's buffer starts at its offset in it.
static inline uint64_t base_offset(Resource* r) { return resource_buffer_offset(r); }

static void D3DAPI copy_buffer_region(ID3D12GraphicsCommandList* list, ID3D12Resource* dest, UINT64 dest_offset,
                                      ID3D12Resource* source, UINT64 source_offset, UINT64 bytes) {
    Resource* to = static_cast<Resource*>(dest);
    Resource* from = static_cast<Resource*>(source);
    L(list)->calls.copies++;
    const bool ran = to->h && from->h;
    if (ran) {
        work(L(list));
        XS_LIST_NOTE(H(list), "CopyBufferRegion", to->h, from->h, bytes);
        H(list)->CopyBufferRegion(to->h, dest_offset + base_offset(to), from->h, source_offset + base_offset(from), bytes);
    } else {
        L(list)->calls.unresolved_addresses++;
    }
    if (to->address && dest_offset <= UINT64_MAX - to->address) taint_copy(L(list), to->address + dest_offset, bytes, ran);
}

// CopyMemoryToMemoryX: the console's copy of bytes between two GPU addresses (= title addresses). Both ends go through
// the address map (two table reads each, as a bind); each must lie whole in one region, whose host buffer is a pool's,
// a page home's or a block's: one host CopyBufferRegion between them, no copy of ours and no allocation. The title's
// own barriers order it as on the console (the host's copy is "copy" work for them). Not done (counted, said once
// each): an end that is no title memory of ours, or that runs past its region (a copy across two regions would be two
// copies; the title has not asked for one yet); overlapping ranges of one buffer (the host's copy has no memmove).
static std::atomic<uint64_t> g_sync_none;            // title texture barriers with SYNC_NONE on a side
static std::atomic<uint64_t> g_m2m_calls, g_m2m_bytes, g_m2m_unresolved, g_m2m_overlap;
static const bool g_m2m_on = !env_off_early(L"XL_COPY_MEMORY");   // 0: left out as before (a test's control)
static bool memory_range(List* l, uint64_t address, uint64_t bytes, host::ID3D12Resource** buffer, uint64_t* offset) {
    uint64_t room = 0;
    if (!host_address(l, address, &room) || room < bytes) {
        return false;
    }
    const Region* r = l->last_region;   // host_address left the region it resolved there
    if (!r || !r->buffer) {
        return false;
    }
    *buffer = r->buffer;
    *offset = r->buffer_offset + (address - r->base);
    return true;
}
static void D3DAPI copy_memory_to_memory_x(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS to,
                                           D3D12_GPU_VIRTUAL_ADDRESS from, UINT64 bytes, D3D12XBOX_COPY_FLAGS) {
    List* l = L(list);
    l->calls.copies++;
    if (!bytes) {
        return;
    }
    struct CopyTaint {   // (eitaint, audit S5: every return below leaves the copy out: its destination is tainted)
        List* l;
        uint64_t to, bytes;
        bool ran = false;
        ~CopyTaint() { taint_copy(l, to, bytes, ran); }
    } taint{l, to, bytes};
    g_m2m_calls.fetch_add(1, std::memory_order_relaxed);
    if (!g_m2m_on) {
        return;
    }
    host::ID3D12Resource *dst = nullptr, *src = nullptr;
    uint64_t dst_at = 0, src_at = 0;
    if (!memory_range(l, to, bytes, &dst, &dst_at) || !memory_range(l, from, bytes, &src, &src_at)) {
        l->calls.unresolved_addresses++;
        if (g_m2m_unresolved.fetch_add(1, std::memory_order_relaxed) < 4) {
            xl::log("d3d12_xs: CopyMemoryToMemoryX(%#llx <- %#llx, %llu bytes): an end is not title memory of ours whole "
                    "(destination %s, source %s): left out",
                    (unsigned long long)to, (unsigned long long)from, (unsigned long long)bytes, dst ? "found" : "NOT found",
                    src ? "found" : (dst ? "NOT found" : "not looked at"));
        }
        return;
    }
    if (dst == src && dst_at < src_at + bytes && src_at < dst_at + bytes) {
        if (g_m2m_overlap.fetch_add(1, std::memory_order_relaxed) < 4) {
            xl::log("TODO d3d12_xs: CopyMemoryToMemoryX(%#llx <- %#llx, %llu bytes) with overlapping ranges: left out",
                    (unsigned long long)to, (unsigned long long)from, (unsigned long long)bytes);
        }
        return;
    }
    work(l);
    taint.ran = true;
    l->h->CopyBufferRegion(dst, dst_at, src, src_at, bytes);
    g_m2m_bytes.fetch_add(bytes, std::memory_order_relaxed);
}
static void copy_memory_log() {
    if (g_sync_none.load()) {
        xl::log("d3d12_xs barriers: %llu texture barriers of the title with SYNC_NONE before or after", g_sync_none.load());
    }
    if (g_m2m_calls.load()) {
        xl::log("d3d12_xs CopyMemoryToMemoryX: %llu calls, %.1f MiB copied; left out: %llu with an end outside title "
                "memory of ours, %llu overlapping",
                g_m2m_calls.load(), g_m2m_bytes.load() / 1048576.0, g_m2m_unresolved.load(), g_m2m_overlap.load());
    }
}

// A placed texture the GPU does not write (xs.h, placed_cpu_texture) is read through its record's host texture and
// turns GPU-written when it is written (the copy's destination).
static host::ID3D12Resource* copy_source(Resource* r) {
    if (placed_cpu_texture(r)) {
        D3D12_RESOURCE_DESC d;
        resource_desc_of(r, &d);
        return texture_placed_source(r, &d);
    }
    return r->h || SUCCEEDED(resource_realize(r)) ? r->h : nullptr;
}
static bool copy_location(const D3D12_TEXTURE_COPY_LOCATION* in, host::D3D12_TEXTURE_COPY_LOCATION* out, bool dest) {
    static_assert(sizeof *in == sizeof *out);
    memcpy(out, in, sizeof *out);
    Resource* r = static_cast<Resource*>(in->pResource);
    host::ID3D12Resource* h = !r ? nullptr : dest ? (resource_gpu_written(r) ? r->h : nullptr) : copy_source(r);
    if (!h) {
        return false;
    }
    if (is_d16s8(r) && in->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && in->SubresourceIndex >= plane0_subresources(r)) {
        d16s8_counters.copies_refused.fetch_add(1, std::memory_order_relaxed);   // the stencil plane: no host home
        return false;
    }
    if (in->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && (unsigned)in->PlacedFootprint.Footprint.Format == kX16G8) {
        d16s8_counters.copies_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    touch(r);
    out->pResource = h;
    if (in->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        out->PlacedFootprint.Offset += base_offset(r);
        if ((out->PlacedFootprint.Offset & 511) && !g_host.unrestricted_copy_pitch) {
            // The console places subresources at 256 bytes; this host needs 512 for a copy (TODO: a staging copy).
            static std::atomic<long> said;
            if (said.fetch_add(1) < 4) {
                xl::log("TODO d3d12_xs: a copy footprint at offset %#llx: the host takes 512-byte placement only",
                        out->PlacedFootprint.Offset);
            }
        }
        out->PlacedFootprint.Footprint.Format = host_format(in->PlacedFootprint.Footprint.Format);
        if ((unsigned)in->PlacedFootprint.Footprint.Format == kD16S8 || (unsigned)in->PlacedFootprint.Footprint.Format == kR16X8) {
            // the depth plane of D16_UNORM_S8_UINT: 2 bytes a texel on both sides; the host texture is R16_TYPELESS
            out->PlacedFootprint.Footprint.Format = host::DXGI_FORMAT_R16_TYPELESS;
        }
    }
    return true;
}

static void D3DAPI copy_texture_region(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT x,
                                       UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* box) {
    host::D3D12_TEXTURE_COPY_LOCATION to, from;
    L(list)->calls.copies++;
    if (copy_location(dest, &to, true) && copy_location(source, &from, false)) {
        work(L(list));
        XS_LIST_NOTE(H(list), "CopyTextureRegion", to.pResource, from.pResource, to.Type * 16 + from.Type);
        H(list)->CopyTextureRegion(&to, x, y, z, &from, (const host::D3D12_BOX*)box);
    } else {
        L(list)->calls.unresolved_addresses++;
    }
}
static void D3DAPI copy_texture_region_x(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dest,
                                         UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* source,
                                         const D3D12_BOX* box, D3D12XBOX_COPY_FLAGS) {
    copy_texture_region(list, dest, x, y, z, source, box);
}

static void D3DAPI copy_resource(ID3D12GraphicsCommandList* list, ID3D12Resource* dest, ID3D12Resource* source) {
    Resource* to = static_cast<Resource*>(dest);
    Resource* from = static_cast<Resource*>(source);
    L(list)->calls.copies++;
    host::ID3D12Resource* source_h = resource_gpu_written(to) ? copy_source(from) : nullptr;
    if (!source_h) {
        L(list)->calls.unresolved_addresses++;
        return;
    }
    work(L(list));
    if (to->dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        // Buffers may be ranges of larger host buffers: copy the range, not the host resource.
        XS_LIST_NOTE(H(list), "CopyResource (buffers)", to->h, from->h, 0);
        H(list)->CopyBufferRegion(to->h, base_offset(to), from->h, base_offset(from),
                                  to->width < from->width ? to->width : from->width);
    } else {
        XS_LIST_NOTE(H(list), "CopyResource", to->h, source_h, 0);
        H(list)->CopyResource(to->h, source_h);
    }
}
static void D3DAPI copy_resource_x(ID3D12GraphicsCommandList* list, ID3D12Resource* dest, ID3D12Resource* source,
                                   D3D12XBOX_COPY_FLAGS) {
    copy_resource(list, dest, source);
}

static void D3DAPI resolve_subresource(ID3D12GraphicsCommandList* list, ID3D12Resource* dest, UINT dest_sub,
                                       ID3D12Resource* source, UINT source_sub, DXGI_FORMAT format) {
    L(list)->calls.copies++;
    if (dest && !resource_gpu_written(static_cast<Resource*>(dest))) {   // (a placed CPU-filled texture turns GPU-written)
        L(list)->calls.unresolved_addresses++;
        return;
    }
    work(L(list));
    XS_LIST_NOTE(H(list), "ResolveSubresource", host_of(dest), host_of(source), format);
    H(list)->ResolveSubresource(host_of(dest), dest_sub, host_of(source), source_sub, host_format(format));
}

// Topologies: the console has its own beside the PC's (TRIANGLEFAN 6, RECTLIST 17, LINELOOP 18, QUADLIST 19, QUADSTRIP
// 20, and hardware-only values up to 32; patch lists 33.. are the PC's). Given to the host as they are, they hung the
// RTX 5080 (TDR, DXGI_ERROR_DEVICE_HUNG on the game's second frame, even with every draw left out; found 2026-11-29
// by leaving calls out one group at a time); WARP takes them silently. They become the nearest host topology;
// what a draw with them would need (a rectangle's fourth corner, a quad's second triangle, a fan's or loop's own
// order) is for the translated vertex shaders / an index expansion: counted until then.
static std::atomic<uint64_t> g_console_topologies;
static host::D3D12_PRIMITIVE_TOPOLOGY host_topology(D3D12_PRIMITIVE_TOPOLOGY topology) {
    const unsigned t = (unsigned)topology;
    if (t <= 5 || (t >= 10 && t <= 13) || (t >= 33 && t <= 64)) {
        return (host::D3D12_PRIMITIVE_TOPOLOGY)t;   // the same number on both
    }
    g_console_topologies++;
    static std::atomic<long> said;
    if (said.fetch_add(1) < 8) {
        xl::log("TODO d3d12_xs: console-only primitive topology %u: drawn as the nearest host topology for now", t);
    }
    switch (t) {
    case 18: return host::D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;        // LINELOOP: the closing line is missing
    case 20: return host::D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;    // QUADSTRIP: the same triangles
    case 6:                                                         // TRIANGLEFAN
    case 17:                                                        // RECTLIST: three corners per rectangle
    case 19:                                                        // QUADLIST
    default: return host::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}
uint64_t console_topologies() { return g_console_topologies.load(); }

static void D3DAPI set_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    L(list)->calls.other++;
    L(list)->rect = topology == D3D_PRIMITIVE_TOPOLOGY_RECTLIST;   // completed by the pipeline's geometry stage
    hs::topology(L(list), host_topology(topology));
}
static void D3DAPI set_viewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports) {
    L(list)->calls.other++;
    hs::viewports(L(list), count, (const host::D3D12_VIEWPORT*)viewports);
}
static void D3DAPI set_scissors(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects) {
    L(list)->calls.other++;
    hs::scissors(L(list), count, rects);
}
static void D3DAPI set_blend_factor(ID3D12GraphicsCommandList* list, const FLOAT factor[4]) {
    L(list)->calls.other++;
    hs::blend(L(list), factor);
}
static void D3DAPI set_stencil_ref(ID3D12GraphicsCommandList* list, UINT ref) {
    L(list)->calls.other++;
    hs::stencil(L(list), ref);
}
// Immediate samplers (xs_device.cpp): the pipeline's block in the derived signature's last table, when
// pipeline, root signature or sampler heap changed and the block bound is another. One compare when nothing changes.
static void block_bind(List* l, bool compute) {
    const uint16_t block = compute ? l->need_block_compute : l->need_block_graphics;
    if (!block) return;
    uint8_t& use = compute ? l->compute : l->graphics;
    uint16_t& current = compute ? l->block_compute : l->block_graphics;
    if (block == current) {
        use = kRun;
        return;
    }
    const RootSignature* root = compute ? l->root_compute : l->root_graphics;
    DescriptorHeap* heap = l->sampler_heap;
    if (root && root->sampler_param != 0xFF && !heap && !l->view_heap) {
        // A list with only root descriptors may never call SetDescriptorHeaps.
        // No title tables are bound at this point.
        if ((heap = immediate_default_heap())) {
            host::ID3D12DescriptorHeap* heaps[] = {heap->h};
            hs::heaps(l, 1, heaps);
            l->sampler_heap = heap;
        }
    }
    if (!root || root->sampler_param == 0xFF || !heap || !heap->immediate_first) {
        use = kSkipSamplerHeap;
        return;
    }
    const host::D3D12_GPU_DESCRIPTOR_HANDLE start{heap->host_gpu + (UINT64)(heap->immediate_first +
                                                    (block - 1u)) * heap->host_increment};
    hs::table(l, compute, root->sampler_param, start.ptr);
    current = block;
    use = kRun;
}

void list_block_bind(List* l, bool compute) { block_bind(l, compute); }

// XL_GFX_SKIP=<hex record key>[,...] (diagnosis, off when unset): draws of these graphics records (the base record's
// graphics_key, as the frame dump names them) are left out by name, to see which records make which pixels.
static bool gfx_skip_listed(const Pipeline* p) {
    static const std::vector<uint64_t> keys = [] {
        std::vector<uint64_t> out;
        wchar_t value[1024];
        const DWORD n = GetEnvironmentVariableW(L"XL_GFX_SKIP", value, _countof(value));
        if (!n || n >= _countof(value)) return out;
        for (const wchar_t* c = value; *c;) {
            wchar_t* end;
            const uint64_t k = wcstoull(c, &end, 16);
            if (end == c) break;
            if (k) out.push_back(k);
            c = *end ? end + 1 : end;
        }
        xl::log("d3d12_xs: XL_GFX_SKIP names %zu graphics records: their draws are left out (diagnosis)", out.size());
        return out;
    }();
    if (keys.empty()) return false;
    const Pipeline* base = p->base ? p->base : p;
    return std::find(keys.begin(), keys.end(), base->graphics_key) != keys.end();
}

static void D3DAPI set_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) {
    // A pipeline whose shaders are not translated yet is not given to the host at all: what it would draw is left
    // out (counted), which is cheaper and safer than a host pipeline that may not fit the bound targets.
    Pipeline* p = static_cast<Pipeline*>(pipeline);
    List* l = L(list);
    l->calls.pipelines++;
    host::ID3D12PipelineState* h;
    uint16_t verdict;
    uint8_t use = pipeline_use(p, &h, &verdict);
    if (!p->compute && use == kRun && gfx_skip_listed(p)) {
        static const uint16_t skip = xsb::verdict("graphics record named by XL_GFX_SKIP (diagnosis)");
        use = kSkipStandin, verdict = skip, h = nullptr;
    }
    list_pipeline_state(l, p, use);
    if (p->compute) {
        l->compute_verdict = verdict;
    } else {
        l->graphics_verdict = verdict;
    }
    if (h) {
        hs::pso(l, h);
    }
    block_bind(l, p->compute);
}

static D3D12XBOX_RESOURCE_BARRIER_ACTIONS D3DAPI resource_barrier(ID3D12GraphicsCommandList* list, UINT count,
                                                                 const D3D12_RESOURCE_BARRIER* barriers) {
    static_assert(sizeof(D3D12_RESOURCE_BARRIER) == sizeof(host::D3D12_RESOURCE_BARRIER));
    List* l = L(list);
    SubmitCounters& s = submit_counters;
    l->calls.barriers += count;
    s.barriers_in.fetch_add(count, std::memory_order_relaxed);
    s.barrier_calls_in.fetch_add(1, std::memory_order_relaxed);
    for (; count; count--, barriers++) {
        host::D3D12_RESOURCE_BARRIER b;
        memcpy(&b, barriers, sizeof b);
        b.Flags = (host::D3D12_RESOURCE_BARRIER_FLAGS)(barriers->Flags & 3);
        if (barriers->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            Resource* r = static_cast<Resource*>(barriers->Transition.pResource);
            const uint32_t before = host_state(barriers->Transition.StateBefore);
            const uint32_t after = host_state(barriers->Transition.StateAfter);
            // Ranges of a block's buffer have no state of their own on the host (upload memory is always readable,
            // readback memory always a copy destination); resources without a host object have none.
            if (r && r->h && resource_in_pool(r)) {
                if (before != after) {
                    pool_transition(l, r, before, after);
                } else {
                    s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            if (!r || !r->h || resource_is_range(r)) {
                s.barriers_unbacked.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            uint32_t hb = before, ha = after;
            if (r->flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
                if (((hb ^ ha) & 0x8) && twin_kind(r) && twin_find(r).depth) {
                    // TODO: the twins follow enhanced barriers only (the title's); a legacy UAV transition of a twinned
                    // depth copies nothing (counted).
                    twin_counters.legacy.fetch_add(1, std::memory_order_relaxed);
                }
                // The host's depth resource has no unordered access (host_resource_flags): the title's UAV state on it
                // is depth write there, as its UAV layouts are (depth_layout); nothing on the host writes it as a UAV.
                hb = hb & 0x8 ? 0x10 : hb;
                ha = ha & 0x8 ? 0x10 : ha;
            }
            if (l->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE || l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY) {
                const uint32_t allowed = l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY ? kCopyStates : kComputeStates;
                if ((hb | ha) & ~allowed) {
                    if (r->dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                        // A texture keeps its state across lists: a part of it cannot be left out here. Left out whole
                        // (the host resource stays as it was; said).
                        s.barriers_dropped_list_type.fetch_add(1, std::memory_order_relaxed);
                        if (hb != ha) {
                            list_type_said(l, "a texture's transition", hb, ha);
                        }
                        continue;
                    }
                    // A buffer decays to common at every submission: the states this list type has are enough.
                    hb &= allowed;
                    ha &= allowed;
                    s.barriers_list_type.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (hb == ha) {
                s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (is_d16s8(r) && b.Transition.Subresource != 0xffffffffu && b.Transition.Subresource >= plane0_subresources(r)) {
                d16s8_counters.barriers_dropped.fetch_add(1, std::memory_order_relaxed);   // plane 1: no host home
                continue;
            }
            b.Transition.pResource = r->h;
            b.Transition.StateBefore = (host::D3D12_RESOURCE_STATES)hb;
            b.Transition.StateAfter = (host::D3D12_RESOURCE_STATES)ha;
            add_legacy(l, b);
            continue;
            b.Transition.pResource = r->h;
            b.Transition.StateBefore = (host::D3D12_RESOURCE_STATES)before;
            b.Transition.StateAfter = (host::D3D12_RESOURCE_STATES)after;
        } else if (barriers->Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            b.UAV.pResource = host_of(barriers->UAV.pResource);
            if (barriers->UAV.pResource && !b.UAV.pResource) {
                s.barriers_unbacked.fetch_add(1, std::memory_order_relaxed);
                continue;   // a record without a host object: nothing wrote it on the host
            }
            const Resource* r = static_cast<const Resource*>(barriers->UAV.pResource);
            if ((r && (r->flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) || l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY) {
                // a depth resource takes no unordered access on the host; a copy list has none
                s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        } else if (barriers->Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            b.Aliasing.pResourceBefore = host_of(barriers->Aliasing.pResourceBefore);
            b.Aliasing.pResourceAfter = host_of(barriers->Aliasing.pResourceAfter);
        } else {
            continue;
        }
        add_legacy(l, b);
    }
    barriers_done(l);
    return (D3D12XBOX_RESOURCE_BARRIER_ACTIONS)0;
}

// ResetX: Reset with flags about the console GPU's state and cache syncs at the start of the list.
static HRESULT D3DAPI list_reset_x(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                   ID3D12PipelineState* initial, D3D12XBOX_COMMAND_LIST_RESET_FLAGS) {
    return list_reset(list, allocator, initial);
}
// ResourceBarrierX: the same barriers with flags for the console's shared resources. PREVENT_PIPELINE_SYNC (the docs:
// no cache invalidation or writeback, states still change) has no host counterpart: a host transition always orders;
// they are given as transitions.
static void D3DAPI resource_barrier_x(ID3D12GraphicsCommandList6* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers,
                                      D3D12XBOX_RESOURCE_BARRIER_SHARED_FLAGS,
                                      D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS* actions) {
    if (actions) {
        *actions = {};   // no syncs of the console GPU's caches are due
    }
    resource_barrier(list, count, barriers);
}

// A texture barrier of a depth resource. The host's depth has no unordered access (host_resource_flags): the title's
// UAV layouts are depth write on direct lists, the compute queue's common layout on compute lists (depth_layout), and its
// UAV access is depth write (or common) with them. A side that became a depth write is synchronised with SYNC_ALL (the
// title's compute or non-pixel stages do not go with depth access on the host). A barrier between UAV sides only orders
// unordered access, of which there is none on the host: left out. On compute and copy lists nothing may name a depth
// layout or access: left out (a transition there is said; the host resource keeps its layout). False: left out.
// A texture barrier's subresources on a D16_UNORM_S8_UINT texture, whose host texture has its depth plane only
// (xs_resource.cpp host_format): plane 1 alone is left out, a range over both planes keeps plane 0. False: left out.
static bool d16s8_range(const Resource* r, host::D3D12_BARRIER_SUBRESOURCE_RANGE* range) {
    if (!range->NumMipLevels) {   // the index form: one subresource, or 0xffffffff for all
        if (range->IndexOrFirstMipLevel != 0xffffffffu && range->IndexOrFirstMipLevel >= plane0_subresources(r)) {
            d16s8_counters.barriers_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    if (range->FirstPlane >= 1) {
        d16s8_counters.barriers_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (range->NumPlanes > 1) {
        range->NumPlanes = 1;
        d16s8_counters.barriers_narrowed.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

static bool depth_barrier(List* l, host::D3D12_TEXTURE_BARRIER* t) {
    const uint32_t uav = host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, dsw = host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
    const bool uav_only = t->AccessBefore == uav && t->AccessAfter == uav;
    const host::D3D12_BARRIER_LAYOUT before = depth_layout(t->LayoutBefore), after = depth_layout(t->LayoutAfter);
    auto side = [&](host::D3D12_BARRIER_LAYOUT layout, host::D3D12_BARRIER_SYNC* sync, host::D3D12_BARRIER_ACCESS* access) {
        if (!(*access & uav) || (*access & host::D3D12_BARRIER_ACCESS_NO_ACCESS)) {
            return;
        }
        uint32_t a = *access & ~uav;
        if (layout == host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE) {
            a |= dsw;
            if (*sync) {
                *sync = host::D3D12_BARRIER_SYNC_ALL;
            }
        }
        *access = (host::D3D12_BARRIER_ACCESS)a;   // 0: COMMON (the compute queue's common layout)
    };
    side(before, &t->SyncBefore, &t->AccessBefore);
    side(after, &t->SyncAfter, &t->AccessAfter);
    t->LayoutBefore = before;
    t->LayoutAfter = after;
    if (uav_only && before == after && !(t->Flags & host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD)) {
        submit_counters.barriers_noop.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (l->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        const uint32_t depth_access = dsw | host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
        auto depth_layout_of = [](host::D3D12_BARRIER_LAYOUT x) {
            return x == host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE || x == host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
        };
        if (depth_layout_of(before) || depth_layout_of(after) || ((t->AccessBefore | t->AccessAfter) & depth_access)) {
            submit_counters.barriers_dropped_list_type.fetch_add(1, std::memory_order_relaxed);
            if (before != after) {
                list_type_said(l, "a depth texture's layout change", (uint32_t)before, (uint32_t)after);
            }
            return false;
        }
    }
    return true;
}

// Twins of depth resources (xs.h "Twins of depth resources", xs_twin.cpp). The twin and the stencil home live in
// DIRECT_QUEUE_COMMON (unordered access, shader reads and copies without a layout change), so their barriers only order
// accesses. The depth twin holds the depth plane while the title has it in a UAV layout: a barrier into a UAV layout
// copies the subresources it names depth -> twin, a barrier out of one twin -> depth, both on the recording list at the
// title's barrier; a side the title discards (DISCARD, UNDEFINED) copies nothing. The host depth keeps the layout it had
// before (depth_layout: depth write while the title's is a UAV layout), so nothing else of the depth path changes.
// XL_DEPTH_TWIN_COPY=0 records no copies (the control of xstest --depth-twin: its readbacks must then fail).
static const bool g_twin_copies = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_DEPTH_TWIN_COPY", v, 4) && v[0] == L'0');
}();
// XL_DEPTH_TWIN_WHOLE=0: copies of every mip and slice go one subresource at a time as before CopyResource took them
// (the control of xstest --depth-twin check H).
static const bool g_twin_whole = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_DEPTH_TWIN_WHOLE", v, 4) && v[0] == L'0');
}();
static const host::D3D12_BARRIER_ACCESS kTwinAny = (host::D3D12_BARRIER_ACCESS)(
    host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
    host::D3D12_BARRIER_ACCESS_COPY_SOURCE | host::D3D12_BARRIER_ACCESS_COPY_DEST);
static inline bool uav_layout(host::D3D12_BARRIER_LAYOUT x) {
    return x == host::D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS || x == host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
           x == host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS;
}
// What a barrier's subresource range names of a depth resource: the mips and slices, and which planes.
struct TwinRange {
    uint32_t first_mip = 0, mips = 0, first_slice = 0, slices = 0;
    bool plane0 = false, plane1 = false;
};
static TwinRange twin_range(const Resource* r, const host::D3D12_BARRIER_SUBRESOURCE_RANGE& s) {
    TwinRange x;
    const uint32_t mips = r->mips, slices = r->depth_or_array, sub0 = mips * slices;
    if (!s.NumMipLevels) {   // the index form
        if (s.IndexOrFirstMipLevel == 0xffffffffu) {
            x = {0, mips, 0, slices, true, is_d16s8(r)};
        } else if (s.IndexOrFirstMipLevel < sub0) {
            x = {s.IndexOrFirstMipLevel % mips, 1, s.IndexOrFirstMipLevel / mips, 1, true, false};
        } else if (is_d16s8(r) && s.IndexOrFirstMipLevel < 2 * sub0) {
            const uint32_t i = s.IndexOrFirstMipLevel - sub0;
            x = {i % mips, 1, i / mips, 1, false, true};
        }
        return x;
    }
    x.first_mip = s.IndexOrFirstMipLevel;
    x.mips = s.NumMipLevels;
    x.first_slice = s.FirstArraySlice;
    x.slices = s.NumArraySlices;
    if (x.first_mip >= mips || x.first_slice >= slices) {
        return {};
    }
    x.mips = x.mips < mips - x.first_mip ? x.mips : mips - x.first_mip;
    x.slices = x.slices < slices - x.first_slice ? x.slices : slices - x.first_slice;
    x.plane0 = s.FirstPlane == 0 && s.NumPlanes >= 1;
    x.plane1 = is_d16s8(r) && s.FirstPlane + s.NumPlanes > 1;
    return x;
}
// The same mips and slices on a twin (one plane).
static host::D3D12_BARRIER_SUBRESOURCE_RANGE twin_subresources(const TwinRange& x) {
    host::D3D12_BARRIER_SUBRESOURCE_RANGE s{};
    s.IndexOrFirstMipLevel = x.first_mip;
    s.NumMipLevels = x.mips;
    s.FirstArraySlice = x.first_slice;
    s.NumArraySlices = x.slices;
    s.FirstPlane = 0;
    s.NumPlanes = 1;
    return s;
}
static void twin_sync(List* l, host::ID3D12Resource* h, const TwinRange& x, host::D3D12_BARRIER_SYNC sync_before,
                      host::D3D12_BARRIER_ACCESS access_before, host::D3D12_BARRIER_SYNC sync_after,
                      host::D3D12_BARRIER_ACCESS access_after) {
    host::D3D12_TEXTURE_BARRIER b{};
    b.SyncBefore = sync_before;
    b.SyncAfter = sync_after;
    b.AccessBefore = access_before;
    b.AccessAfter = access_after;
    b.LayoutBefore = b.LayoutAfter = host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON;
    b.pResource = h;
    b.Subresources = twin_subresources(x);
    add_texture(l, b);
}
// Whole-subresource copies between the depth and its twin (same family, same mips and slices: bit for bit). A range of
// every mip and slice of a single-plane host depth is one CopyResource (audit S6.3); else one CopyTextureRegion each.
// A D32_FLOAT_S8X24 depth has two planes and its twin one: always per subresource, the plane-0 index on both sides
// (mip + slice * mips), never CopyResource (which would need the same planes).
static void twin_copies(List* l, const Resource* r, host::ID3D12Resource* to, host::ID3D12Resource* from,
                        const TwinRange& x, bool to_twin, uint32_t texel) {
    work(l);   // the barriers before the copies go out first
    uint64_t bytes = 0;
    for (uint32_t mip = x.first_mip; mip < x.first_mip + x.mips; mip++) {
        const uint64_t w = r->width >> mip ? r->width >> mip : 1, h = r->height >> mip ? r->height >> mip : 1;
        bytes += w * h * texel * x.slices;
    }
    const bool whole = g_twin_whole && !is_d32s8(r) && x.first_mip == 0 && x.mips == r->mips && x.first_slice == 0 &&
                       x.slices == r->depth_or_array;   // (single-plane host depths: R16 / R32 families)
    if (whole) {
        l->h->CopyResource(to, from);
        twin_counters.whole_copies.fetch_add(1, std::memory_order_relaxed);
    } else {
        for (uint32_t slice = x.first_slice; slice < x.first_slice + x.slices; slice++) {
            for (uint32_t mip = x.first_mip; mip < x.first_mip + x.mips; mip++) {
                host::D3D12_TEXTURE_COPY_LOCATION d{}, s{};
                d.pResource = to;
                d.Type = host::D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                d.SubresourceIndex = mip + slice * (uint32_t)r->mips;
                s = d;
                s.pResource = from;
                l->h->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            }
        }
    }
    (to_twin ? twin_counters.copies_to_twin : twin_counters.copies_to_depth)
        .fetch_add((uint64_t)x.mips * x.slices, std::memory_order_relaxed);
    twin_counters.copy_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (is_d32s8(r)) {   // (also counted apart: the D32S8 twins are opt-in, XL_DEPTH_TWIN_D32S8)
        (to_twin ? twin_counters.d32s8_copies_to_twin : twin_counters.d32s8_copies_to_depth)
            .fetch_add((uint64_t)x.mips * x.slices, std::memory_order_relaxed);
        twin_counters.d32s8_copy_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
}
// Names of the host's barrier layouts, for the log lines of twinned records left as before.
static const char* layout_name(host::D3D12_BARRIER_LAYOUT x) {
    static const char* const names[] = {"COMMON", "GENERIC_READ", "RENDER_TARGET", "UNORDERED_ACCESS", "DEPTH_STENCIL_WRITE",
                                        "DEPTH_STENCIL_READ", "SHADER_RESOURCE", "COPY_SOURCE", "COPY_DEST", "RESOLVE_SOURCE",
                                        "RESOLVE_DEST", "SHADING_RATE_SOURCE", "VIDEO_DECODE_READ", "VIDEO_DECODE_WRITE",
                                        "VIDEO_PROCESS_READ", "VIDEO_PROCESS_WRITE", "VIDEO_ENCODE_READ", "VIDEO_ENCODE_WRITE",
                                        "DIRECT_QUEUE_COMMON", "DIRECT_QUEUE_GENERIC_READ", "DIRECT_QUEUE_UNORDERED_ACCESS",
                                        "DIRECT_QUEUE_SHADER_RESOURCE", "DIRECT_QUEUE_COPY_SOURCE", "DIRECT_QUEUE_COPY_DEST",
                                        "COMPUTE_QUEUE_COMMON", "COMPUTE_QUEUE_GENERIC_READ", "COMPUTE_QUEUE_UNORDERED_ACCESS",
                                        "COMPUTE_QUEUE_SHADER_RESOURCE", "COMPUTE_QUEUE_COPY_SOURCE", "COMPUTE_QUEUE_COPY_DEST",
                                        "30", "DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE"};
    return x == host::D3D12_BARRIER_LAYOUT_UNDEFINED ? "UNDEFINED" : (unsigned)x < 32 ? names[x] : "?";
}
// A twinned record's barrier the twins do not follow: counted, the first 8 of each kind said with the layouts by name.
static void twin_left(std::atomic<uint64_t>& counter, const char* what, const Resource* r, const host::D3D12_TEXTURE_BARRIER& t) {
    if (counter.fetch_add(1, std::memory_order_relaxed) < 8) {
        xl::log("d3d12_xs twin: TODO %s: depth %p (%llu x %u x %u, format %u), layout %s -> %s, access %#x -> %#x, flags %#x: "
                "left as before (the twin is not copied)",
                what, r, (unsigned long long)r->width, (unsigned)r->height, (unsigned)r->depth_or_array, (unsigned)r->format,
                layout_name(t.LayoutBefore), layout_name(t.LayoutAfter), (unsigned)t.AccessBefore, (unsigned)t.AccessAfter,
                (unsigned)t.Flags);
    }
}
// A texture barrier of a depth resource that may have twins. True: the host depth's barrier is recorded here too (the
// caller goes on with the next); false: the caller records the depth's barrier as before (`t` unchanged).
static bool twin_barrier(List* l, Resource* r, const host::D3D12_TEXTURE_BARRIER& t) {
    const host::D3D12_BARRIER_LAYOUT cq_uav = host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS;
    const bool ub = uav_layout(t.LayoutBefore), ua = uav_layout(t.LayoutAfter);
    const TwinRange x = twin_range(r, t.Subresources);
    const bool into = !ub && ua && x.plane0 && (r->flags & 0x4);
    TwinPair p = into && l->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT && t.LayoutAfter != cq_uav
                     ? twin_enter(r)   // made and given memory at the first transition into a UAV layout
                     : twin_find(r);
    if (!p.depth && !p.stencil) {
        return false;
    }
    if (l->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        // DIRECT_QUEUE_COMMON is the direct queue's; the host's depth layouts are too (depth_barrier leaves them out)
        twin_counters.not_direct.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (p.depth && x.plane0 && (t.LayoutBefore == cq_uav || t.LayoutAfter == cq_uav)) {
        // Audit S2: a compute queue's UAV layout on a direct list (the host refuses it there): not a UAV layout of this
        // list, left as before like a non-direct list's barrier.
        twin_left(twin_counters.not_direct, "a compute-queue UAV layout on a direct list", r, t);
        return false;
    }
    const host::D3D12_BARRIER_SYNC all = host::D3D12_BARRIER_SYNC_ALL, copy = host::D3D12_BARRIER_SYNC_COPY;
    const host::D3D12_BARRIER_ACCESS uav = host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
    if (p.stencil && x.plane1) {
        // The stencil home is the stencil plane: whatever the title orders on plane 1 orders it (all accesses).
        TwinRange s = x;
        if (!t.Subresources.NumMipLevels && t.Subresources.IndexOrFirstMipLevel == 0xffffffffu) {
            s = {0, (uint32_t)r->mips, 0, (uint32_t)r->depth_or_array, false, true};
        }
        twin_sync(l, p.stencil, s, all, kTwinAny, all, kTwinAny);
        twin_counters.stencil_syncs.fetch_add(1, std::memory_order_relaxed);
    }
    if (p.depth && x.plane0 && !ub && !ua) {
        // Audit S1: unordered access the twins cannot follow: the common layouts of the queues allow it without a UAV
        // layout, and an access-only barrier may name it. The title's UAV writes there go to the twin and stay there.
        const host::D3D12_BARRIER_LAYOUT dqc = host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON,
                                         cqc = host::D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON;
        const bool common = t.LayoutBefore == dqc || t.LayoutAfter == dqc || t.LayoutBefore == cqc || t.LayoutAfter == cqc;
        const bool uav_access = ((t.AccessBefore | t.AccessAfter) & uav) && !((t.AccessBefore | t.AccessAfter) & host::D3D12_BARRIER_ACCESS_NO_ACCESS);
        if (common || uav_access) {
            twin_left(twin_counters.uav_unseen, common ? "a queue's common layout (unordered access without a UAV layout)"
                                                       : "unordered access outside the UAV layouts", r, t);
        }
    }
    if (!p.depth || !x.plane0 || (!ub && !ua)) {
        return false;
    }
    if (ub && ua) {   // between UAV layouts: the twin's unordered accesses are ordered (the host depth's is a no-op)
        twin_sync(l, p.depth, x, all, uav, all, uav);
        twin_counters.uav_syncs.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const bool discard = (t.Flags & host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0;
    if (!p.bound) {
        // no memory under the twin: into a UAV layout its memory could not be bound (logged); out of one it never
        // entered one through a barrier (it started in another layout): nothing of it to keep
        twin_left(twin_counters.out_unbound, "a barrier on a depth twin without memory", r, t);
        return false;
    }
    if (into && (discard || t.LayoutBefore == host::D3D12_BARRIER_LAYOUT_UNDEFINED || !g_twin_copies)) {
        twin_sync(l, p.depth, x, all, kTwinAny, all, uav);   // nothing to keep: the twin's earlier accesses are done
        twin_counters.discards.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!into && !(r->flags & 0x4)) {
        return false;
    }
    if (!into && (t.LayoutAfter == host::D3D12_BARRIER_LAYOUT_UNDEFINED || !g_twin_copies)) {
        twin_counters.discards.fetch_add(1, std::memory_order_relaxed);
        return false;   // the title keeps nothing of it
    }
    host::D3D12_TEXTURE_BARRIER d = t;   // the host depth's: around the copy
    d.pResource = r->h;
    d.Flags = host::D3D12_TEXTURE_BARRIER_FLAG_NONE;
    if (is_d16s8(r) && !d16s8_range(r, &d.Subresources)) {
        return false;
    }
    const host::D3D12_BARRIER_LAYOUT dsw = host::D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
    if (!into && discard) {
        // Audit S6.3: out of the UAV layout with DISCARD: the title keeps nothing of the twin's contents, no copy. The
        // host depth's barrier discards from UNDEFINED (the host allows DISCARD only there).
        d.LayoutBefore = host::D3D12_BARRIER_LAYOUT_UNDEFINED;
        d.SyncBefore = all;
        d.AccessBefore = host::D3D12_BARRIER_ACCESS_NO_ACCESS;
        d.LayoutAfter = depth_layout(t.LayoutAfter);
        d.SyncAfter = t.SyncAfter;
        d.AccessAfter = t.AccessAfter;
        if (d.AccessAfter & uav) {   // (as depth_barrier: unordered access of the depth is the twin's)
            d.AccessAfter = (host::D3D12_BARRIER_ACCESS)((d.AccessAfter & ~uav) |
                                                         (d.LayoutAfter == dsw ? host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE : 0));
        }
        d.Flags = host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
        add_texture(l, d);
        twin_counters.discards.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (into) {
        d.LayoutBefore = depth_layout(t.LayoutBefore);
        d.LayoutAfter = host::D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        d.SyncAfter = copy;
        d.AccessAfter = host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
        add_texture(l, d);
        twin_sync(l, p.depth, x, all, kTwinAny, copy, host::D3D12_BARRIER_ACCESS_COPY_DEST);
        twin_copies(l, r, p.depth, r->h, x, true, p.texel);
        d.LayoutBefore = host::D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        d.SyncBefore = copy;
        d.AccessBefore = host::D3D12_BARRIER_ACCESS_COPY_SOURCE;
        d.LayoutAfter = dsw;   // the host depth's layout while the title's is a UAV layout (depth_layout)
        d.SyncAfter = host::D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        d.AccessAfter = host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
        add_texture(l, d);
        twin_sync(l, p.depth, x, copy, host::D3D12_BARRIER_ACCESS_COPY_DEST, all, uav);
        return true;
    }
    twin_sync(l, p.depth, x, all, uav, copy, host::D3D12_BARRIER_ACCESS_COPY_SOURCE);
    d.LayoutBefore = dsw;   // (what depth_barrier made of the title's way into the UAV layout, or the way in above)
    d.SyncBefore = all;
    d.AccessBefore = host::D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
    d.LayoutAfter = host::D3D12_BARRIER_LAYOUT_COPY_DEST;
    d.SyncAfter = copy;
    d.AccessAfter = host::D3D12_BARRIER_ACCESS_COPY_DEST;
    add_texture(l, d);
    twin_copies(l, r, r->h, p.depth, x, false, p.texel);
    d.LayoutBefore = host::D3D12_BARRIER_LAYOUT_COPY_DEST;
    d.SyncBefore = copy;
    d.AccessBefore = host::D3D12_BARRIER_ACCESS_COPY_DEST;
    d.LayoutAfter = depth_layout(t.LayoutAfter);
    d.SyncAfter = t.SyncAfter;
    d.AccessAfter = t.AccessAfter;
    add_texture(l, d);   // (the twin's next accesses come after a barrier into a UAV layout, which orders them)
    return true;
}

// Enhanced barriers (ID3D12GraphicsCommandList7::Barrier): the PC's structures; the host has the same call. The
// resource pointers and the console's layouts 30-32 are translated; barriers on resources that have no host object
// of their own (ranges of a block's buffer, records not yet realised) are left out: there is nothing to synchronise.
static void D3DAPI barrier(ID3D12GraphicsCommandList7* list, UINT32 group_count, const D3D12_BARRIER_GROUP* groups) {
    static_assert(sizeof(D3D12_TEXTURE_BARRIER) == sizeof(host::D3D12_TEXTURE_BARRIER));
    static_assert(sizeof(D3D12_BUFFER_BARRIER) == sizeof(host::D3D12_BUFFER_BARRIER));
    static_assert(sizeof(D3D12_GLOBAL_BARRIER) == sizeof(host::D3D12_GLOBAL_BARRIER));
    List* l = static_cast<List*>(list);
    SubmitCounters& s = submit_counters;
    s.barrier_calls_in.fetch_add(1, std::memory_order_relaxed);
    for (UINT32 g = 0; g < group_count; g++) {
        const D3D12_BARRIER_GROUP& group = groups[g];
        l->calls.barriers += group.NumBarriers;
        s.barriers_in.fetch_add(group.NumBarriers, std::memory_order_relaxed);
        if (trace_sync_left() > 0) {
            for (UINT32 i = 0; i < group.NumBarriers && i < 4; i++) {
                if (group.Type == D3D12_BARRIER_TYPE_GLOBAL) {
                    const D3D12_GLOBAL_BARRIER& b = group.pGlobalBarriers[i];
                    xl::log("d3d12_xs sync: list %p Barrier global sync %#x->%#x access %#x->%#x", l->h, b.SyncBefore,
                            b.SyncAfter, b.AccessBefore, b.AccessAfter);
                } else if (group.Type == D3D12_BARRIER_TYPE_TEXTURE) {
                    const D3D12_TEXTURE_BARRIER& b = group.pTextureBarriers[i];
                    Resource* r = static_cast<Resource*>(b.pResource);
                    xl::log("d3d12_xs sync: list %p Barrier texture %p (host %p, %llu x %u fmt %u) sync %#x->%#x access "
                            "%#x->%#x layout %d->%d flags %#x subresources %u+%u",
                            l->h, r, r ? r->h : nullptr, r ? (uint64_t)r->width : 0, r ? (unsigned)r->height : 0,
                            r ? (unsigned)r->format : 0, b.SyncBefore, b.SyncAfter, b.AccessBefore, b.AccessAfter,
                            (int)b.LayoutBefore, (int)b.LayoutAfter, (unsigned)b.Flags, b.Subresources.IndexOrFirstMipLevel,
                            b.Subresources.NumMipLevels);
                } else {
                    const D3D12_BUFFER_BARRIER& b = group.pBufferBarriers[i];
                    xl::log("d3d12_xs sync: list %p Barrier buffer %p sync %#x->%#x access %#x->%#x", l->h, b.pResource,
                            b.SyncBefore, b.SyncAfter, b.AccessBefore, b.AccessAfter);
                }
            }
        }
        if (group.Type == D3D12_BARRIER_TYPE_GLOBAL) {
            for (UINT32 i = 0; i < group.NumBarriers; i++) {
                host::D3D12_GLOBAL_BARRIER b;
                memcpy(&b, &group.pGlobalBarriers[i], sizeof b);
                if (!b.SyncBefore && !b.SyncAfter) {
                    s.barriers_noop.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                add_global(l, b);
            }
        } else if (group.Type == D3D12_BARRIER_TYPE_TEXTURE) {
            for (UINT32 i = 0; i < group.NumBarriers; i++) {
                Resource* r = static_cast<Resource*>(group.pTextureBarriers[i].pResource);
                if (!r || !r->h) {
                    s.barriers_unbacked.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                host::D3D12_TEXTURE_BARRIER t;
                memcpy(&t, &group.pTextureBarriers[i], sizeof t);
                t.LayoutBefore = host_layout(group.pTextureBarriers[i].LayoutBefore);
                t.LayoutAfter = host_layout(group.pTextureBarriers[i].LayoutAfter);
                // Aliasing as on the console (xs_home.cpp): a target that shares tiles with another starts from
                // UNDEFINED with its compression metadata initialised, as every first use of placed memory must on
                // the host. One byte compare on the record for every other barrier.
                if (t.LayoutBefore == host::D3D12_BARRIER_LAYOUT_UNDEFINED && !(t.Flags & host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD) &&
                    (r->flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) &&
                    home::target_is_aliased(r) && l->h->GetType() == host::D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    t.Flags = (host::D3D12_TEXTURE_BARRIER_FLAGS)(t.Flags | host::D3D12_TEXTURE_BARRIER_FLAG_DISCARD);
                    home::discard_added();
                }
                if (twin_kind(r) && twin_barrier(l, r, t)) {
                    continue;   // the depth's twins: copies and the host depth's barriers recorded there
                }
                if ((r->flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !depth_barrier(l, &t)) {
                    continue;
                }
                if (t.SyncAfter == host::D3D12_BARRIER_SYNC_NONE || t.SyncBefore == host::D3D12_BARRIER_SYNC_NONE) {
                    // The host's rule for SYNC_NONE: nothing before (SyncBefore) / after (SyncAfter) it may touch the
                    // subresources in the same ExecuteCommandLists (#1417). Counted and the first said (README).
                    if (g_sync_none.fetch_add(1, std::memory_order_relaxed) < 6) {
                        xl::log("d3d12_xs barriers: texture %p (host %p, %llu x %u x %u, format %u, flags %#x) on a list of "
                                "type %d: sync %#x -> %#x, access %#x -> %#x, layout %d -> %d, flags %#x, subresources "
                                "%u+%u",
                                r, r->h, (unsigned long long)r->width, (unsigned)r->height, (unsigned)r->depth_or_array,
                                (unsigned)r->format, (unsigned)r->flags, (int)l->m_Type, (unsigned)t.SyncBefore,
                                (unsigned)t.SyncAfter, (unsigned)t.AccessBefore, (unsigned)t.AccessAfter,
                                (int)t.LayoutBefore, (int)t.LayoutAfter, (unsigned)t.Flags,
                                t.Subresources.IndexOrFirstMipLevel, t.Subresources.NumMipLevels);
                    }
                }
                if (is_d16s8(r) && !d16s8_range(r, &t.Subresources)) {
                    continue;
                }
                t.pResource = r->h;
                add_texture(l, t);
            }
        } else {
            for (UINT32 i = 0; i < group.NumBarriers; i++) {
                Resource* r = static_cast<Resource*>(group.pBufferBarriers[i].pResource);
                // Ranges of a pool's buffer: the barrier is on the whole pool buffer (buffer barriers are whole).
                if (!r || !r->h || (resource_is_range(r) && !resource_in_pool(r))) {
                    s.barriers_unbacked.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                host::D3D12_BUFFER_BARRIER b;
                memcpy(&b, &group.pBufferBarriers[i], sizeof b);
                b.Offset = 0;
                b.Size = UINT64_MAX;
                b.pResource = r->h;
                add_buffer(l, b);
            }
        }
    }
    barriers_done(l);
}

static void D3DAPI set_descriptor_heaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps) {
    host::ID3D12DescriptorHeap* h[4];
    UINT n = 0, view_at = 4;
    List* l = L(list);
    auto* old_view_heap = l->view_heap;
    auto* old_sampler_heap = l->sampler_heap;
    l->sampler_heap = nullptr;
    l->view_heap = nullptr;
    for (UINT i = 0; i < count && n < 4; i++) {
        if (heaps[i]) {
            DescriptorHeap* heap = static_cast<DescriptorHeap*>(heaps[i]);
            h[n++] = heap->h;
            if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER || heap->desc.Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED) {
                l->sampler_heap = heap;
            } else if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                l->view_heap = heap;
                view_at = n - 1;
            }
        }
    }
    if (l->view_heap != old_view_heap) memset(l->taint_entry, 0, sizeof l->taint_entry);   // (eitaint: entries of the old heap)
    windows_heaps(l, old_view_heap);   // a view heap with windows: the one the list keeps (or the identity window)
    if (l->windowed && view_at < 4) h[view_at] = l->view_heap->win[l->window].h;
    if (!l->sampler_heap && n < 4) {
        // This heap belongs to the layer and survives replay of any recorded list.
        if (DescriptorHeap* heap = immediate_default_heap()) {
            l->sampler_heap = heap;
            h[n++] = heap->h;
        }
    }
    l->calls.other++;
    if (old_view_heap != l->view_heap || old_sampler_heap != l->sampler_heap) {
        l->compute_view_tables_bound = 0;
        l->graphics_view_tables_bound = 0;
        l->alias_params = 0;
    }
    if (g_dred_markers && (old_view_heap != l->view_heap || old_sampler_heap != l->sampler_heap)) {
        memset(l->dred_tables, 0, sizeof l->dred_tables);
        if (l->dred_roots)
            for (auto& side : l->dred_roots->sides)
                for (auto& arg : side.args)
                    if (arg.entries)
                        arg = {};
    }
    hs::heaps(l, n, h);
    l->global_version[0] = l->global_version[1] = 0;
    l->block_graphics = l->block_compute = 0;   // tables of another heap are unset
    block_bind(l, false);
    block_bind(l, true);
}

// Root views bound to a placeholder are forgotten only when the HOST's root signature changes: two title signature
// objects with one blob share one interned host signature (xs_resource.cpp root_intern), and setting the same host
// signature again keeps its arguments ("If the root signature is redundantly set to the same one currently set,
// existing root signature bindings do not become stale": directx-specs ResourceBinding, "Changing root signature"), so
// a placeholder bound under the one is still bound under the other (audit rootview SHOULD-FIX 3; before, the title's
// pointer was compared: the layer forgot the placeholder, the host kept it, a later draw reading it ran).
static const bool g_root_placeholder_by_title = [] {
    wchar_t v[4];
    // XL_ROOT_PLACEHOLDER_BY_TITLE=1 (control only): placeholders forgotten when the TITLE's root signature object
    // changes, as before the audit, although the host keeps the arguments when both share one host signature
    return GetEnvironmentVariableW(L"XL_ROOT_PLACEHOLDER_BY_TITLE", v, 4) == 1 && v[0] == L'1';
}();
// Returns whether the HOST signature changes: the refused tables and the raw-UAV alias copies the host keeps bound are
// forgotten on that too, not on the title's pointer (audit rootview-2 NIT E, the same class as SHOULD-FIX 3).
static inline bool root_placeholders_on_signature(List* l, bool compute, ID3D12RootSignature* signature) {
    const RootSignature* before = compute ? l->root_compute : l->root_graphics;
    const RootSignature* now = static_cast<RootSignature*>(signature);
    const bool host_changed = (before ? before->h : nullptr) != (now ? now->h : nullptr);
    if (g_root_placeholder_by_title ? before != now : host_changed) {
        l->root_placeholders[compute] = 0;   // the arguments of another host signature: stale, set anew
        l->root_memo[compute] = 0;
    }
    (compute ? l->root_zero_compute : l->root_zero_graphics) = l->root_placeholders[compute] != 0;
    return host_changed;
}
static void root_far_zero(List* l, bool compute, const RootSignature* root);   // (translator 132, below)
static void D3DAPI set_compute_root_signature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* signature) {
    L(list)->calls.other++;
    const bool host_changed = root_placeholders_on_signature(L(list), true, signature);
    if (host_changed) { L(list)->failed_tables[1] = 0; L(list)->alias_params = 0; }
    if (L(list)->root_compute != signature) L(list)->compute_view_tables_bound = 0;
    if (g_dred_markers && L(list)->root_compute != signature) {
        memset(L(list)->dred_tables[1], 0, sizeof L(list)->dred_tables[1]);
        if (L(list)->dred_roots)
            roots(L(list), true) = {};
    }
    L(list)->global_version[1] = 0;
    if (L(list)->windowed)
        windows_root(L(list), true, static_cast<RootSignature*>(signature), L(list)->root_compute != signature);
    L(list)->root_compute = signature ? static_cast<RootSignature*>(signature) : nullptr;
    hs::root(L(list), true, signature ? static_cast<RootSignature*>(signature)->h : nullptr);
    if (host_changed) root_far_zero(L(list), true, L(list)->root_compute);   // (translator 132)
    L(list)->block_compute = 0;
    block_bind(L(list), true);
}
static void D3DAPI set_graphics_root_signature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* signature) {
    L(list)->calls.other++;
    const bool host_changed = root_placeholders_on_signature(L(list), false, signature);
    if (host_changed) L(list)->failed_tables[0] = 0;
    if (L(list)->root_graphics != signature) L(list)->graphics_view_tables_bound = 0;
    if (g_dred_markers && L(list)->root_graphics != signature) {
        memset(L(list)->dred_tables[0], 0, sizeof L(list)->dred_tables[0]);
        if (L(list)->dred_roots)
            roots(L(list), false) = {};
    }
    L(list)->global_version[0] = 0;
    if (L(list)->windowed)
        windows_root(L(list), false, static_cast<RootSignature*>(signature), L(list)->root_graphics != signature);
    L(list)->root_graphics = signature ? static_cast<RootSignature*>(signature) : nullptr;
    hs::root(L(list), false, signature ? static_cast<RootSignature*>(signature)->h : nullptr);
    if (host_changed) root_far_zero(L(list), false, L(list)->root_graphics);   // (translator 132)
    L(list)->block_graphics = 0;   // a new signature: its arguments are unset
    block_bind(L(list), false);
}

// Diagnostic handle for an unresolved view table. The failed bind also suppresses dependent commands.
// the null block of the list's CBV/SRV/UAV heap (xs.h kNullEntries), which reads zeros and drops writes. Before, such
// a table was left unset (an unresolved handle: the host reads whatever was bound, or nothing) or bound at entry 0 of
// the heap (beyond the host heap: the title's views there, of any kind, read and written by the program).
static inline bool null_table(List* l, DescriptorHeap* heap, host::D3D12_GPU_DESCRIPTOR_HANDLE* out) {
    if (!heap) {
        heap = l->view_heap;   // (an unresolved handle of a view table)
    }
    if (!heap || !heap->null_first) {
        return false;   // (a sampler heap, or no view heap bound: the caller's choice, counted)
    }
    l->calls.zero_tables++;
    l->table_how = 2;
    out->ptr = heap->host_gpu + (UINT64)heap->null_first * heap->host_increment;
    return true;
}

// A table bind: the title's GPU handle is the address of the entry in its heap's memory; the host's handle is the
// same index in the host heap (a table reaching beyond the host part: a copy in the bind ring). One small table read,
// one multiply.
// eiroot (2026-12-05): a compute table whose span (declared, or as far as ANY program built for the signature reads)
// passes the end of the title's heap. The title's per-frame descriptor ring puts the one-entry table of 7ddd8310 (which
// writes the ExecuteIndirect record of b7d3fdc27846c8ae) within the signature's read span (186: another program of the
// signature reads entry 185) of the heap's end. The bind failed (ring_table: invalid extent), the dispatches of that
// table were left out ("descriptor table unavailable at bind"), the record's reset with them, while the consumer ran on
// an uninitialised record (garbage group counts: the async queue starved, the title's watchdog fired). Entries past the
// heap's end do not exist on the console either; what a program reads of the table is its own extent. So the span is
// cut at the heap's end and table_extent_bound leaves out, by name, exactly the dispatches whose program reads past it.
// Graphics tables keep the old refusal (no per-program extent check there). XL_TABLE_HEAP_END=refuse: the old bind.
// g_table_heap_end_refused (audit N2 of eifix: before one counter labelled "graphics"): [0] graphics tables (no per-program
// extent check there yet: S2), [1] compute tables with XL_TABLE_HEAP_END=refuse; such a bind fails (table_how 2).
static std::atomic<uint64_t> g_table_heap_end_cut, g_table_heap_end_refused[2];
static bool table_heap_end_cut_on() {
    static const bool on = [] {
        wchar_t v[16];
        return !(GetEnvironmentVariableW(L"XL_TABLE_HEAP_END", v, 16) && !wcscmp(v, L"refuse"));
    }();
    return on;
}
static inline bool host_table(List* l, D3D12_GPU_DESCRIPTOR_HANDLE handle, host::D3D12_GPU_DESCRIPTOR_HANDLE* out,
                              const RootSignature* root, UINT parameter, DescriptorHeap* heap, bool compute = false) {
    if (root && root->global_param != 0xff && parameter >= root->global_param) return false;
    if (!heap) {
        l->calls.unresolved_addresses++;
        l->table_entry = 0x1FFFFFFF;   // (DRED markers: no entry)
        if (handle.ptr && root && parameter < root->layout_params && root->param_kind[parameter] == kParamTable) {
            return null_table(l, nullptr, out);   // (view tables only: a sampler table needs a sampler heap's handle)
        }
        return false;
    }
    uint32_t index = heap_index(heap, handle.ptr);
    l->table_entry = index;
    if (index >= heap->count) { l->table_how = 2; return false; }
    l->table_how = 0;
    // The table's length: the declared one, or as far as the programs built for this signature read, if further (the
    // title's programs read entries its tables do not declare: the start screen's composite reads entries 1 and 2 of a
    // table declared with one). Used for the descriptor identities and for the bind ring's copies.
    uint32_t span = 0;
    if (root && parameter < root->params && root->table_span) {
        const uint32_t declared = root->table_span[parameter];
        const uint32_t read = root->read_span ? root->read_span[parameter].load(std::memory_order_relaxed) : 0;
        span = declared == ~0u ? (read ? read : declared) : declared > read ? declared : read;
    }
    if (span && span != UINT32_MAX && span > heap->count - index && heap == l->view_heap) {
        if (compute && table_heap_end_cut_on()) {
            const uint64_t n = g_table_heap_end_cut.fetch_add(1, std::memory_order_relaxed);
            if (n < 8 || (n & (n - 1)) == 0)
                xl::log("d3d12_xs: compute table root %u at entry %u with span %u passes the heap's end (%u entries): cut to %u "
                        "(the programs' own extents decide; %llu so far)", parameter, index, span, heap->count, heap->count - index, n + 1);
            span = heap->count - index;
        } else {
            g_table_heap_end_refused[compute].fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (heap->tag_gen && span) {
        // entries the title filled itself (xs_device.cpp)
        descriptor_sync(heap, index, span);
    }
    // The use signal of texture eviction: one relaxed store when the frame changed (xs.h, bound_frame).
    if (std::atomic<uint32_t>* bound = heap->bound_frame.load(std::memory_order_acquire)) {
        const uint32_t frame = (uint32_t)counters.frames.load(std::memory_order_relaxed);
        std::atomic<uint32_t>& at = bound[index >> 12];
        if (at.load(std::memory_order_relaxed) != frame) {
            at.store(frame, std::memory_order_relaxed);
        }
    }
    l->bound_span = span;
    const bool known = span && span != UINT32_MAX;
    if (known && l->windowed && heap == l->view_heap && span <= heap->count - index) {
        // Heap windows (xs_windows.cpp): no copy; the host handle is made for the window in use (windows_table).
        l->bound_revision = ring_revision(heap, index, span);
        l->bound_float_inputs = l->bound_float_outputs = 0;   // direct: the evidence is read live, as for `h`
        l->table_how = 3;
        out->ptr = 0;
        return true;
    }
    if (index < heap->host_count &&
        (known ? span <= heap->host_count - index : heap->host_count == heap->count)) {
        l->bound_revision = ring_revision(heap, index, span);
        l->bound_float_inputs = l->bound_float_outputs = 0; // direct static tables are checked only when a pipeline asks
        out->ptr = heap->host_gpu + (UINT64)index * heap->host_increment;
        return true;
    }
    uint64_t gpu;
    if (heap->ring && ring_table(l, heap, index, span, &gpu, &l->bound_revision, 0, 0, heap->window_identity)) {
        l->calls.ring_tables++;
        l->table_how = 1;
        out->ptr = gpu;
        return true;
    }
    g_descriptors_beyond_host.fetch_add(1, std::memory_order_relaxed);
    l->table_how = 2;
    return false;
}

uint64_t dword_test_counter(const char* name);
uint64_t ring_test_counter(const char* name) {
    struct Row { const char* name; const std::atomic<uint64_t>* value; };
    static const Row rows[] = {{"real_pipelines", &counters.real_pipelines}, {"compute_table_refusals", &g_compute_table_refusals},
                               {"dispatches_recorded", &counters.total[offsetof(ListCalls, dispatches) / sizeof(uint32_t)]},
                               {"cbv_empty", &g_cbv_empty}, {"raw_alias_binds", &g_raw_alias_binds},
                               {"table_heap_end_cut", &g_table_heap_end_cut}, {"table_heap_end_short", &g_table_heap_end_short},
                               {"raw_alias_multi", &g_raw_alias_multi}, {"raw_alias_restored", &g_raw_alias_restored},
                               {"raw_alias_refused", &g_raw_alias_refused},
                               {"packed_atomic_refused", &g_typed_refusals[TypedPackedAtomic]},
                               {"exact_r32_texture_refused", &g_typed_refusals[TypedR32Texel]}, {"d16_proven", &g_d16_proven}, {"d16_view_refused", &g_d16_refused[D16Format]},
                               {"d16_backing_refused", &g_d16_refused[D16Backing]}, {"d16_identity_refused", &g_d16_refused[D16Identity]},
                               {"d16_exec_rewritten", &g_d16_exec_rewritten}, {"d16_exec_lost", &g_d16_exec_lost},
                               {"draws_recorded", &counters.total[offsetof(ListCalls, draws) / sizeof(uint32_t)]},
                               {"volume_packing_refused", &g_typed_refusals[TypedPacking]},
                               {"volume_evidence_served", &g_volume_evidence_served},
                               {"typed_rewrites", &g_typed_rewrites}, {"typed_capacity_refused", &g_typed_refusals[TypedCapacity]},
                               {"typed_check_memory_refused", &g_typed_refusals[TypedCheckMemory]}, {"typed_check_blocks", &g_typed_check_blocks},
                               {"volume_assumption_refused", &g_typed_refusals[ConvertAssumption]},
                               {"volume_ring_tables", &counters.total[offsetof(ListCalls, ring_tables) / sizeof(uint32_t)]},
                               {"typed_unproven", &g_typed_refusals[TypedUnproven]},
                               {"typed_outside_refused", &g_typed_refusals[TypedUnresolved]},
                               {"typed_outside_served", &counters.total[offsetof(ListCalls, typed_unchecked) / sizeof(uint32_t)]},
                               {"typed_srv_float_refused", &g_typed_refusals[TypedSrvFloat]},
                               {"title_null_served", &g_title_null_served}, {"title_null_srvs", &g_title_null_srvs},
                               {"typed_srv_uint_refused", &g_typed_refusals[TypedSrvUint]},
                               {"typed_uav_float_refused", &g_typed_refusals[TypedUavFloat]},
                               {"typed_uav_uint_refused", &g_typed_refusals[TypedUavUint]},
                               {"typed_constant_refused", &g_typed_refusals[TypedConstant]},
                               {"channel_class_dispatches", &g_channel_class_binds},
                               {"channel_class_draws", &counters.total[offsetof(ListCalls, channel_class_draws) / sizeof(uint32_t)]},
                               {"channel_class_draws_float", &counters.total[offsetof(ListCalls, channel_class_draws_float) / sizeof(uint32_t)]},
                               {"conversion_decoded", &counters.total[offsetof(ListCalls, conversion_calls) / sizeof(uint32_t) + 7]}};
    for (const Row& r : rows) {
        if (name && !strcmp(name, r.name)) {
            return r.value->load();
        }
    }
    if (name && !strncmp(name, "dword_", 6)) return dword_test_counter(name + 6);   // xs_device.cpp (translator 118)
    if (name && !strncmp(name, "raw_uav_reason_", 15)) {
        for (unsigned i = 2; i < unsigned(RawUav::Count); ++i)
            if (!strcmp(name + 15, kRawUavReason[i])) return g_raw_uav_refusals[i].load();
    }
    if (name && !strncmp(name, "volume_bad_", 11) && name[11] >= '0' && name[11] < '0' + VolumeBadCount && !name[12]) {
        uint64_t n = 0;   // volume_bad_<why>: bad slots of refused commands for that reason, all formats
        for (const auto& c : g_volume_bad[name[11] - '0']) n += c.load();
        return n;
    }
    if (name && !strcmp(name, "title_null_volumes")) return title_null_volumes();
    if (name && !strcmp(name, "layer_null_volumes")) return layer_null_volumes();
    constexpr char packing_prefix[] = "volume_packing_format_";
    if (name && !strncmp(name, packing_prefix, sizeof(packing_prefix) - 1)) {
        const char* digits = name + sizeof(packing_prefix) - 1;
        char* end = nullptr;
        const unsigned long format = strtoul(digits, &end, 10);
        if (end != digits && !*end && format < _countof(g_volume_packing_formats)) return g_volume_packing_formats[format].load();
    }
    if (name) {
        const uint64_t v = descriptor_test_counter(name);   // guest copies of buffer UAVs (xs_device.cpp)
        if (v != ~0ull) return v;
    }
    return ring_count(name);
}
static void D3DAPI set_compute_table(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    host::D3D12_GPU_DESCRIPTOR_HANDLE h;
    List* l = L(list);
    l->calls.table_binds++;
    const uint64_t table_bit = index < 64 ? 1ull << index : 0;
    l->compute_view_tables_bound &= ~table_bit;
    DescriptorHeap* heap = heap_of(base.ptr);
    if (l->root_compute && index >= l->root_compute->global_param) return;
    l->alias_params &= ~table_bit;
    l->failed_tables[1] |= table_bit;
    const bool bound = host_table(l, base, &h, l->root_compute, index, heap, true);
    if (index < 16)   // (eitaint: the entry, also when the bind failed; table_entry is set by host_table when the heap is known)
        l->taint_entry[1][index] = heap && heap == l->view_heap && l->table_entry < heap->count ? l->table_entry + 1 : 0;
    if (bound) {
        // heap windows: the host handle for the window in use, or at the next dispatch (xs_windows.cpp)
        const bool now = !l->windowed || windows_table(l, true, index, heap, &h.ptr);
        if (l->table_how != 2) l->failed_tables[1] &= ~table_bit;
        if (table_bit && l->table_how != 2 && heap && heap == l->view_heap) {
            l->compute_view_tables_bound |= table_bit;
            l->compute_tables[index] = {h.ptr, l->bound_revision, l->bound_float_inputs, l->bound_float_outputs, l->table_entry, l->bound_span};
        }
        if (now) hs::table(l, true, index, h.ptr);
        if (g_dred_markers && index < 64) {
            auto* heap = L(list)->view_heap;
            auto& arg = roots(L(list)).args[index];
            arg = {};
            if (heap && heap->host_increment && h.ptr >= heap->host_gpu && !l->windowed) {
                UINT64 diff = h.ptr - heap->host_gpu;
                UINT64 entry = diff / heap->host_increment;
                if (entry < heap->host_total && diff % heap->host_increment == 0)
                    arg = {heap->host_cpu + diff, heap->host_total - (UINT)entry, base.ptr};
            }
        }
        if (g_dred_markers && index < 8) {
            L(list)->dred_tables[1][index] = (uint32_t)L(list)->table_how << 30 | 1u << 29 | (L(list)->table_entry & 0x1FFFFFFF);
        }
    }
}
static void D3DAPI set_graphics_table(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    host::D3D12_GPU_DESCRIPTOR_HANDLE h;
    L(list)->calls.table_binds++;
    const uint64_t bit = index < 64 ? 1ull << index : 0;
    L(list)->graphics_view_tables_bound &= ~bit;
    if (L(list)->root_graphics && index >= L(list)->root_graphics->global_param) return;
    L(list)->failed_tables[0] |= bit;
    DescriptorHeap* table_heap = heap_of(base.ptr);
    const bool bound = host_table(L(list), base, &h, L(list)->root_graphics, index, table_heap);
    if (index < 16)   // (eitaint, as set_compute_table)
        L(list)->taint_entry[0][index] =
            table_heap && table_heap == L(list)->view_heap && L(list)->table_entry < table_heap->count ? L(list)->table_entry + 1 : 0;
    if (bound) {
        // heap windows: the host handle for the window in use, or at the next draw (xs_windows.cpp). First, as in
        // set_compute_table: for a windowed table host_table gives 0 and windows_table fills the handle; a table the
        // bound window shows is not dirty, so the draw's emit never repairs a handle stored before (audit B2).
        // XL_WINDOWS_TEST_TABLE_FIRST=1 (test control only, xstest --windows case 12): the old order.
        static const bool old_order = [] {
            wchar_t v[4];
            return GetEnvironmentVariableW(L"XL_WINDOWS_TEST_TABLE_FIRST", v, 4) == 1 && v[0] == L'1';
        }();
        auto* l = L(list);
        const bool store = bit && l->table_how != 2 && table_heap && table_heap == l->view_heap;
        if (store && old_order) l->graphics_tables[index] = {h.ptr, l->table_entry, l->bound_span};
        const bool now = !l->windowed || windows_table(l, false, index, table_heap, &h.ptr);
        if (l->table_how != 2) l->failed_tables[0] &= ~bit;
        if (store) {
            l->graphics_view_tables_bound |= bit;
            if (!old_order) l->graphics_tables[index] = {h.ptr, l->table_entry, l->bound_span};
        }
        if (now) hs::table(l, false, index, h.ptr);
        if (g_dred_markers && index < 64) {
            auto* heap = L(list)->view_heap;
            auto& arg = roots(L(list), false).args[index];
            arg = {};
            if (heap && heap->host_increment && h.ptr >= heap->host_gpu && !L(list)->windowed) {
                UINT64 diff = h.ptr - heap->host_gpu;
                UINT64 entry = diff / heap->host_increment;
                if (entry < heap->host_total && diff % heap->host_increment == 0)
                    arg = {heap->host_cpu + diff, heap->host_total - (UINT)entry, base.ptr};
            }
        }
        if (g_dred_markers && index < 8) {
            L(list)->dred_tables[0][index] = (uint32_t)L(list)->table_how << 30 | 1u << 29 | (L(list)->table_entry & 0x1FFFFFFF);
        }
    }
}

// Root constants. On the console a root signature's arguments are consecutive user-data dwords, and the header's
// inline call stores as many values as it is given: the title sets 4 values on a parameter declared with 3, and 6 on
// one declared with 5 (seen when the world starts; the host's debug layer: #709 "go out of bounds"), i.e. it sets a
// parameter and the first value of the next constants parameter in one call. On the host that call is undefined: the
// runtime does not check it and the driver copies the values over whatever follows the parameter in its root
// arguments (a table's or a root view's address). So values past a parameter's end go where the console puts them:
// into the following constants parameters, in order; values that would land on a table or a root view are left out
// (the title has to set that parameter again before it draws, on the console too; counted). Cost: one compare per call
// while the values fit. XL_ROOT_CONSTANT_SPILL=0: values past the end are only left out (the control of xstest --jobs check 4; never passed on).
static std::atomic<uint64_t> g_constant_spills, g_constant_spilled_values, g_constant_dropped_values;
static const bool g_constant_spill = [] {
    wchar_t value[8];
    return !(GetEnvironmentVariableW(L"XL_ROOT_CONSTANT_SPILL", value, 8) && value[0] == L'0');
}();
static void root_constants_spill(List* l, bool compute, const RootSignature* root, UINT index, UINT count,
                                 const uint32_t* data, UINT offset) {
    g_constant_spills.fetch_add(1, std::memory_order_relaxed);
    bool first = true;
    while (count && index < root->layout_params && index < root->global_param && root->param_kind[index] == kParamConstants && (first || g_constant_spill)) {
        const UINT room = root->param_values[index] > offset ? root->param_values[index] - offset : 0;
        const UINT n = count < room ? count : room;
        if (n) {
            if (l->windowed) windows_constants(l, compute, index, offset, n, data);
            if (compute) {
                if (g_dred_markers)
                    remember_constants(l, true, index, offset, n, data);
                hs::constants(l, true, index, n, data, offset);
            } else {
                if (g_dred_markers)
                    remember_constants(l, false, index, offset, n, data);
                hs::constants(l, false, index, n, data, offset);
            }
            if (!first) {
                g_constant_spilled_values.fetch_add(n, std::memory_order_relaxed);
            }
        }
        // (an offset past this parameter counts on into the next one, as the dwords do)
        offset = offset > root->param_values[index] ? offset - root->param_values[index] : 0;
        data += n;
        count -= n;
        index++;
        first = false;
    }
    if (count) {
        g_constant_dropped_values.fetch_add(count, std::memory_order_relaxed);
        static std::atomic<long> said;
        if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
            xl::log("d3d12_xs: root constants past the end of their parameter: %u value(s) would land on parameter %u "
                    "(%s): left out (the console overwrites that argument; the title sets it again before it draws)",
                    count, index, index >= root->layout_params ? "beyond the signature" : "a table or a root view");
        }
    }
}
static inline bool root_constants_fit(const RootSignature* root, UINT index, UINT count, UINT offset) {
    if (root && root->global_param != 0xff && index >= root->global_param) return false;
    return !root || root->layout_params == 0xFF || index >= root->layout_params ||
           (root->param_kind[index] == kParamConstants && offset <= root->param_values[index] &&
            count <= root->param_values[index] - offset);
}
void root_constants_log() {
    xl::log("d3d12_xs root constants: %llu calls set values past the end of their parameter (%llu values given to the "
            "following constants parameters as the console's dwords lie, %llu left out: they would land on a table or a "
            "root view)", g_constant_spills.load(), g_constant_spilled_values.load(), g_constant_dropped_values.load());
}
static uint64_t root_view_test_counter(const char* name);
uint64_t root_constants_test_counter(const char* name) {
    return name && !strcmp(name, "constant_spills") ? g_constant_spills.load()
           : name && !strcmp(name, "constant_spilled_values") ? g_constant_spilled_values.load() : root_view_test_counter(name);
}
static void D3DAPI set_compute_constant(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) {
    List* l = L(list);
    l->calls.root_binds++;
    if (root_constants_fit(l->root_compute, index, 1, offset)) {
        if (g_dred_markers)
            remember_constants(l, true, index, offset, 1, &value);
        if (l->windowed) windows_constants(l, true, index, offset, 1, &value);
        hs::constants(l, true, index, 1, &value, offset);
    } else {
        root_constants_spill(l, true, l->root_compute, index, 1, &value, offset);
    }
}
static void D3DAPI set_graphics_constant(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) {
    List* l = L(list);
    l->calls.root_binds++;
    if (root_constants_fit(l->root_graphics, index, 1, offset)) {
        if (g_dred_markers)
            remember_constants(l, false, index, offset, 1, &value);
        if (l->windowed) windows_constants(l, false, index, offset, 1, &value);
        hs::constants(l, false, index, 1, &value, offset);
    } else {
        root_constants_spill(l, false, l->root_graphics, index, 1, &value, offset);
    }
}
static void D3DAPI set_compute_constants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data,
                                         UINT offset) {
    List* l = L(list);
    l->calls.root_binds++;
    if (root_constants_fit(l->root_compute, index, count, offset)) {
        if (g_dred_markers)
            remember_constants(l, true, index, offset, count, (const UINT*)data);
        if (l->windowed) windows_constants(l, true, index, offset, count, data);
        hs::constants(l, true, index, count, data, offset);
    } else {
        root_constants_spill(l, true, l->root_compute, index, count, (const uint32_t*)data, offset);
    }
}
static void D3DAPI set_graphics_constants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data,
                                          UINT offset) {
    List* l = L(list);
    l->calls.root_binds++;
    if (root_constants_fit(l->root_graphics, index, count, offset)) {
        if (g_dred_markers)
            remember_constants(l, false, index, offset, count, (const UINT*)data);
        if (l->windowed) windows_constants(l, false, index, offset, count, data);
        hs::constants(l, false, index, count, data, offset);
    } else {
        root_constants_spill(l, false, l->root_graphics, index, count, (const uint32_t*)data, offset);
    }
}

// Root views: a title address in, a host GPU address out (the list's one-entry cache, else two table reads).
// Since the unified memory work the title's pools are regions (xs_mem.cpp): binds there are the title's memory. A pool
// whose heap is still being opened is waited for at the bind (mem::bind_wait, bounded 5 s, counted: start-up only).
// Exact or refused by name (branch rootview, 2026-12-03). Before, every root view that resolved to no host buffer was
// bound to the zero buffer and its draws ran: the shader read zeros instead of the title's memory, and a root UAV wrote
// into an 8 MiB scratch buffer (a 16 MiB fill ran past its end: MMU faults, a TDR, two nvlddmkm 153 resets, night4fix
// 62aefc7). Now such a view is bound to the zero buffer only as a PLACEHOLDER, its parameter and cause are kept on the
// list (root_placeholders, root_cause), and a draw or dispatch whose pipeline reads that parameter
// (Pipeline::root_params_read, from the programs' reflection) is left out with a named verdict (root_views_check).
// A pipeline that does not read it cannot reach the placeholder (the host program does not declare that parameter):
// it runs. Causes:
// - a null address (the title binds 0 to a parameter; in the world ~6 per frame, lead-night3 w1);
// - a pool whose heap is not open (did not open within the wait, failed, or XL_POOLS=0);
// - an address no host buffer covers (not title memory, an alias or paged range without a region yet);
// - a root constant buffer whose host address is not on 256 bytes: D3D12 binds root CBVs subject to
//   D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT (256; directx-specs ResourceBinding "Root descriptors": "subject to
//   buffer address alignment constraints"), so the host cannot express it.
// XL_ROOT_VIEW_ZERO=1 (control only): the old behaviour (no wait, the zero buffer, the draws run).
// XL_ROOT_VIEW_NULL_READONLY (opt-in, the user's choice after a world measurement; default: refuse): a draw or dispatch
// whose read placeholders are ALL admitted null-address views runs on the zero buffer (reads zeros), counted apart
// (draws_null_read, dispatches_null_read, one line per pipeline naming the value). `placeholder` admits root CBVs only:
// a constant buffer addresses at most D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT (4096) x 16 bytes = 64 KiB, which lies
// inside the 8 MiB zero buffer (xs_resource.cpp zero_buffer_address), so its reads stay there. `placeholder_srv` admits
// root SRVs too: a raw/structured root SRV has no size, a program may read past the 8 MiB (the fault class this branch
// removes; audit rootview-2 SHOULD B), so it is a second, explicit value. Never a UAV, never another cause. On the
// console a GPU access to an unmapped address is a memory exception, so a shipped title most likely never reads them.
// The check is memoised per (pipeline, placeholders) on the list (List::root_memo): an allowed draw then costs a load
// and a list-local add, no call and no shared atomic (audit rootview SHOULD-FIX 4).
// kRootMisaligned4 (translator 118, gate S4): a root SRV or UAV whose title address is not on 4 bytes. The translations
// read root SRV/UAVs as dword buffers (element address >> 2); the console masks the FINAL address of a raw access, which
// a dword buffer at an address off 4 bytes cannot express. Root views off 16 bytes need nothing (GATE-fable.md E).
enum RootCause : uint8_t { kRootNull, kRootPoolNotOpen, kRootNoRegion, kRootMisaligned, kRootMisaligned4, kRootCauses };
static const char* const kRootCauseNames[kRootCauses] = {"null address", "pool whose heap is not open",
                                                         "address no host buffer covers", "CBV not on 256 bytes",
                                                         "SRV/UAV not on 4 bytes"};
static const char* const kRootKindNames[3] = {"CBV", "SRV", "UAV"};
static std::atomic<uint64_t> g_root_cbv_misaligned;
static std::atomic<uint64_t> g_root_view_causes[kRootCauses][3][2];   // binds by cause, kind, side (graphics, compute)
// draws / dispatches left out, by the cause and kind of the first read placeholder, and side
static std::atomic<uint64_t> g_root_view_refused[kRootCauses][3][2];
static std::atomic<uint64_t> g_root_view_pipelines[2];        // distinct pipelines with a draw / dispatch left out
static std::atomic<uint64_t> g_root_view_null_pipelines[2];   // distinct pipelines run reading a null CBV/SRV (switch)
static std::atomic<long> g_root_view_said[kRootCauses];
// Root view kinds (kRootKindNames) below this value are admitted at a null address: 0 none, 1 CBV, 2 CBV and SRV.
static const uint8_t g_root_view_null_readonly = [] {
    wchar_t v[24];
    // XL_ROOT_VIEW_NULL_READONLY=placeholder (opt-in): draws whose only read placeholders are null root CBVs run (zeros);
    // =placeholder_srv: null root SRVs too (their reads have no bound); anything else: refused (the default)
    const DWORD n = GetEnvironmentVariableW(L"XL_ROOT_VIEW_NULL_READONLY", v, 24);
    return uint8_t(n == 11 && !wcscmp(v, L"placeholder") ? 1 : n == 15 && !wcscmp(v, L"placeholder_srv") ? 2 : 0);
}();
static const char* const kNullReadonlyNames[3] = {"unset", "placeholder (CBV)", "placeholder_srv (CBV and SRV)"};
static_assert(4096 * 16 <= (8 << 20), "a null root CBV's reads stay inside the zero buffer");
static const bool g_root_view_zero = [] {
    wchar_t v[4];
    // XL_ROOT_VIEW_ZERO=1 (control only): no wait for a pool, unresolved root views on the zero buffer, their draws run
    return GetEnvironmentVariableW(L"XL_ROOT_VIEW_ZERO", v, 4) == 1 && v[0] == L'1';
}();
// The slow path of a root view that resolved to no host buffer (or a misaligned CBV): classified, counted, said once
// per cause, kept on the list; returns the placeholder.
static __declspec(noinline) uint64_t root_view_placeholder(List* l, bool compute, unsigned kind, UINT index, uint64_t at,
                                                           uint64_t address, bool writable) {
    uint8_t cause = kRootNoRegion;
    if (!at) {
        cause = kRootNull;
    } else if (address && kind) {
        cause = kRootMisaligned4;
    } else if (address) {
        cause = kRootMisaligned;
        g_root_cbv_misaligned.fetch_add(1, std::memory_order_relaxed);
    } else {
        xl_mem_info info;
        if (xl_mem_query((const void*)(uintptr_t)at, &info) &&
            (info.cls == XL_MEM_CLASS_SHARED_CACHED || info.cls == XL_MEM_CLASS_SHARED_WC))
            cause = kRootPoolNotOpen;
    }
    g_root_view_causes[cause][kind][compute].fetch_add(1, std::memory_order_relaxed);
    if (g_root_view_said[cause].load(std::memory_order_relaxed) == 0 && g_root_view_said[cause].fetch_add(1) == 0) {
        const bool admitted = cause == kRootNull && kind < g_root_view_null_readonly;
        xl::log("d3d12_xs: root %s view (%s) at title address %#llx, root parameter %u: %s: bound to a placeholder; a "
                "draw or dispatch whose program reads it %s%s%s", kRootKindNames[kind], compute ? "compute" : "graphics",
                at, index, kRootCauseNames[cause],
                admitted ? "runs on the zero buffer (XL_ROOT_VIEW_NULL_READONLY=" : "is left out by name",
                admitted ? kNullReadonlyNames[g_root_view_null_readonly] : "",
                admitted ? ")" : g_root_view_zero ? " (XL_ROOT_VIEW_ZERO=1: not left out)" : "");
    }
    l->calls.zero_root_views++;
    (compute ? l->root_zero_compute : l->root_zero_graphics) = true;
    l->root_memo[compute] = 0;
    if (index < 64) {
        l->root_placeholders[compute] |= 1ull << index;
        l->root_cause[compute][index] = uint8_t(cause | kind << 4);
    } else {   // (no such parameter in D3D12; if it ever comes: every parameter counts as a placeholder)
        l->root_placeholders[compute] = ~0ull;
        memset(l->root_cause[compute], cause | kind << 4, sizeof l->root_cause[compute]);
    }
    return zero_buffer_address(writable);
}
// A draw or dispatch with placeholders bound, its pipeline not checked against them yet (root_memo 0): true when it runs.
// It runs when its pipeline reads none of them (memoised: kRootMemoRuns), or, with XL_ROOT_VIEW_NULL_READONLY, when every
// one it reads is an admitted null view (placeholder: CBV; placeholder_srv: CBV or SRV) (kRootMemoNullRead). Else it is
// left out by name; a refusal is not memoised (each refused draw comes here and is counted).
bool root_views_check(List* l, bool compute) {
    Pipeline* p = compute ? l->compute_pipeline : l->graphics_pipeline;
    if (p && p->base) p = p->base;
    const uint64_t params = p ? p->root_params_read : ~0ull;
    const uint64_t read = l->root_placeholders[compute] & params;
    uint8_t memo = kRootMemoRuns;
    unsigned long param = 0;
    if (read && !g_root_view_zero) {
        // the read placeholders the opt-in does not admit (a null address of an admitted kind: CBV; SRV with
        // placeholder_srv); the refusal names the lowest of THEM, not a permitted null CBV below it (audit 2 NIT C)
        uint64_t refusing = read;
        if (g_root_view_null_readonly) {
            for (uint64_t m = read; m; m &= m - 1) {
                unsigned long i;
                _BitScanForward64(&i, m);
                const uint8_t c = l->root_cause[compute][i];
                if ((c & 15) == kRootNull && (c >> 4) < g_root_view_null_readonly) refusing &= ~(1ull << i);
            }
        }
        if (refusing) {
            _BitScanForward64(&param, refusing);
            const uint8_t cause = l->root_cause[compute][param] & 15, kind = l->root_cause[compute][param] >> 4;
            static const uint16_t verdicts[kRootCauses] = {
                xsb::verdict("root view at a null title address that the program reads"),
                xsb::verdict("root view in a pool whose heap is not open that the program reads"),
                xsb::verdict("root view at a title address no host buffer covers that the program reads"),
                xsb::verdict("root constant buffer view not on 256 bytes that the program reads")};
            ++g_skipped_by_verdict[verdicts[cause] & 511];
            ++l->calls.standin_draws;
            g_root_view_refused[cause][kind][compute].fetch_add(1, std::memory_order_relaxed);
            if (p && !(p->root_view_said.load(std::memory_order_relaxed) & 1) && !(p->root_view_said.fetch_or(1) & 1)) {
                const uint64_t n = g_root_view_pipelines[compute].fetch_add(1, std::memory_order_relaxed);
                if (n < 256)
                    xl::log("d3d12_xs root view refusal: %s pipeline %016llx (%p) left out from frame %llu on: it reads "
                            "root parameter %lu, a root %s bound to a placeholder (%s); reads mask %016llx, placeholders "
                            "%016llx%s", compute ? "compute" : "graphics", p->key ? p->key : p->graphics_key, (void*)p,
                            counters.frames.load(std::memory_order_relaxed), param, kRootKindNames[kind],
                            kRootCauseNames[cause], params, l->root_placeholders[compute],
                            n == 255 ? " (the last such line: more are counted)" : "");
            }
            return false;
        }
        memo = kRootMemoNullRead;
        if (p && !(p->root_view_said.load(std::memory_order_relaxed) & 2) && !(p->root_view_said.fetch_or(2) & 2)) {
            _BitScanForward64(&param, read);
            const uint64_t n = g_root_view_null_pipelines[compute].fetch_add(1, std::memory_order_relaxed);
            if (n < 64)
                xl::log("d3d12_xs root view null read: %s pipeline %016llx (%p) runs reading root parameter %lu, a null "
                        "root %s on the zero buffer (XL_ROOT_VIEW_NULL_READONLY=%s); reads mask %016llx",
                        compute ? "compute" : "graphics", p->key ? p->key : p->graphics_key, (void*)p, param,
                        kRootKindNames[l->root_cause[compute][param] >> 4],
                        kNullReadonlyNames[g_root_view_null_readonly], params);
        }
    }
    l->root_memo[compute] = memo;   // (a pipeline that runs is published: its reads no longer change)
    return true;
}
// (experiment, branch spikes2; never a default) XL_ROOT_VIEW_GATHER=1: a graphics root SRV into a paged run whose next
// title page is mapped elsewhere (the host's run ends there; the console's view, a descriptor of 4 GiB, reads on) is
// bound to a CPU copy of the title's bytes from the address to the first unmapped page (at most 1 MiB), made at the
// bind through xmem's window into one upload ring of 2 GiB (no fence: a wrap can overwrite bytes a frame in flight
// reads; bytes the GPU writes after the bind are not seen). Tests whether the G-buffer spikes are reads past the run.
static bool root_view_gather_on() {
    static const bool on = [] {
        wchar_t v[8];
        return GetEnvironmentVariableW(L"XL_ROOT_VIEW_GATHER", v, 8) && v[0] == L'1';
    }();
    return on;
}
static std::atomic<uint64_t> g_gathers, g_gather_bytes;
static uint64_t root_view_gather(uint64_t at) {
    constexpr uint64_t kRing = 2ull << 30, kMost = 1u << 20;
    static uint8_t* cpu = nullptr;
    static const uint64_t gpu = [] {
        host::D3D12_HEAP_PROPERTIES heap{};
        heap.Type = host::D3D12_HEAP_TYPE_UPLOAD;
        host::D3D12_RESOURCE_DESC b{};
        b.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = kRing;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        host::ID3D12Resource* r = nullptr;
        if (FAILED(g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &b,
                                                          host::D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                          IID_PPV_ARGS(&r))) ||
            FAILED(r->Map(0, nullptr, (void**)&cpu))) {
            xl::log("d3d12_xs XL_ROOT_VIEW_GATHER: no upload ring");
            return 0ull;
        }
        xl::log("d3d12_xs XL_ROOT_VIEW_GATHER: on (experiment): root SRVs past a paged run read a copy");
        return (uint64_t)r->GetGPUVirtualAddress();
    }();
    static std::atomic<uint64_t> next;
    if (!gpu) return 0;
    const Region* r = region_find(at);
    if (!r || r->kind != kRegionPaged) return 0;
    const uint64_t size = region_size(r);
    if (at - r->base >= size) return 0;
    xl_mem_info q;
    if (!xl_mem_query(reinterpret_cast<const void*>(r->base + size), &q) || !q.here) return 0;   // nothing behind it
    uint64_t n = 0;
    while (n < kMost) {
        if (!xl_mem_query(reinterpret_cast<const void*>(at + n), &q) || !q.here) break;
        n += 65536 - ((at + n) & 0xFFFF);
    }
    if (n > kMost) n = kMost;
    uint64_t o = next.fetch_add((n + 255) & ~255ull, std::memory_order_relaxed) % kRing;
    if (o + n > kRing) o = 0;
    for (uint64_t k = 0; k < n;) {
        const uint64_t piece = (std::min<uint64_t>)(65536 - ((at + k) & 0xFFFF), n - k);
        if (!xl_mem_query(reinterpret_cast<const void*>(at + k), &q) || !q.here) break;
        memcpy(cpu + o + k, q.here, piece);
        k += piece;
    }
    const uint64_t done = g_gathers.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t bytes = g_gather_bytes.fetch_add(n, std::memory_order_relaxed) + n;
    if (done % 50000 == 0) xl::log("d3d12_xs XL_ROOT_VIEW_GATHER: %llu copies, %.1f MiB", done, bytes / 1048576.0);
    return gpu + o;
}
// ---- Root views past their run (translator 132, src\shader\README.md "Root views past their run (132)") ----------------
// A root SRV whose program routes it (Binding::root_far) reads, past the bytes the bind resolved (its room), through the
// raw-window directory by title address. Per title parameter with a far parameter (RootSignature::far_param), every bind
// of the view sets the three root constants {address low, high, room}; a signature change zeroes them. Invariant: a far
// parameter describes the host view bound at its title parameter, or is zero (room 0: every read through the directory;
// address 0: reads of nothing mapped, 0). Graphics only, unless XL_ROOT_FAR=all (no compute program routes otherwise).
static std::atomic<uint64_t> g_far_signatures[2];   // derived signatures without / with far parameters
static std::atomic<uint64_t> g_far_zeroed;          // far parameters zeroed at a signature change
static std::atomic<uint64_t> g_far_refused[2];      // pipelines refused: no root dwords left for a routed view (gfx, cs)
static inline bool root_far_side(bool compute) {
    static const bool all = xsb::root_far_option() == 2;
    return !compute || all;
}
void root_far_signature(const uint8_t far_param[64]) {
    bool any = false;
    for (unsigned i = 0; i < 64; ++i) any |= far_param[i] != 0xFF;
    g_far_signatures[any].fetch_add(1, std::memory_order_relaxed);
}
uint16_t root_far_check(uint64_t routed, const RootSignature* root, bool compute) {
    if (!routed || (root && (routed & ~root->far_mask) == 0)) return 0;
    static const uint16_t verdict = xsb::verdict("root view past its run: no root dwords left for the view's address");
    g_far_refused[compute].fetch_add(1, std::memory_order_relaxed);
    return verdict;
}
static int last_region_kind(const List* l) { return l->last_region ? (int)l->last_region->kind : -1; }
// `kind`: the region the bind resolved to (kRegionOwned .. kRegionBar), -1 unresolved (a placeholder is bound)
static void root_far_bind(List* l, bool compute, const RootSignature* root, UINT index, uint64_t at, uint64_t room, int kind) {
    static const xsb::RootFarMode mode = xsb::root_far_mode();
    uint32_t v[3] = {(uint32_t)at, (uint32_t)(at >> 32), 0};
    if (kind >= 0) {
        if (room > 0xFFFFFFFCull) room = 0xFFFFFFFCull;
        v[2] = (uint32_t)room & ~3u;
        ++l->calls.root_far_binds[kind];
        l->calls.root_far_small += room < 65536;
    } else {
        ++l->calls.root_far_binds[4];
    }
    if (mode == xsb::RootFarMode::Direct) v[2] = 0xFFFFFFFCu;   // the A/B arm: every read direct, as before 132
    else if (mode == xsb::RootFarMode::Always) v[2] = 0;          // the cost bound: every read through the directory
    if (index >= 64) return;   // (no such parameter: far_param has 64 entries, far_view tests index < 64)
    // (rootfar2, audit finding 3) the same values bound again under the same host signature: the host has them (a
    // signature change clears far_bound; a window switch gives them again from windows_root_far's copy). Skipping keeps
    // the cut shadow's constants log from compacting every ~40 binds.
    uint32_t* last = l->far_last[compute][index];
    // (not in a windowed list: its window copy, s.far_values, is kept by windows_root_far with every bind)
    if (!l->windowed && (l->far_bound[compute] >> index & 1) && last[0] == v[0] && last[1] == v[1] && last[2] == v[2]) {
        ++l->calls.root_far_same;
        return;
    }
    memcpy(last, v, sizeof v);
    hs::constants(l, compute, root->far_param[index], 3, v, 0);
    if (l->windowed) windows_root_far(l, compute, index, v);
    l->far_bound[compute] |= 1ull << index;   // (rootfar2) bound under this host signature
    l->far_ever[compute] |= 1ull << index;
}
// (rootfar2, diagnosis, XL_ROOT_FAR_CHECK=1) Each routed bind's (title address, host address, room) of a recording,
// resolved again at submission: a run that moved or changed size between the bind and the submission makes the direct
// part (bind-time run) and the far part (submission-time directory) of one draw read different mappings.
struct FarCheck { uint64_t at, host, room; };
static const bool g_far_check = [] {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"XL_ROOT_FAR_CHECK", v, 8) && v[0] == L'1';   // diagnosis: routed binds' runs and the directory again at submission
}();
static constexpr uint32_t kFarChecks = 8192;
static std::atomic<uint64_t> g_far_dir_same, g_far_dir_differs, g_far_dir_other, g_far_other_said;
static std::atomic<uint64_t> g_far_checked, g_far_moved, g_far_grew, g_far_shrank, g_far_gone, g_far_check_full, g_far_check_said;
static void root_far_check_bind(List* l, uint64_t at, uint64_t host, uint64_t room) {
    if (!g_far_check) return;
    if (!l->far_check) l->far_check = (FarCheck*)calloc(kFarChecks, sizeof(FarCheck));
    if (!l->far_check || l->far_check_n >= kFarChecks) {
        g_far_check_full.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    l->far_check[l->far_check_n++] = {at, host, room};
}
void root_far_check_submit(List* l) {
    if (!g_far_check || !l->far_check) return;
    for (uint32_t i = 0; i < l->far_check_n; ++i) {
        const FarCheck& c = l->far_check[i];
        g_far_checked.fetch_add(1, std::memory_order_relaxed);
        const Region* r = region_find(c.at);
        const uint64_t size = r ? region_size(r) : 0;
        const char* what = nullptr;
        uint64_t host = 0, room = 0;
        if (!r || c.at - r->base >= size) {
            g_far_gone.fetch_add(1, std::memory_order_relaxed);
            what = "no region at submission";
        } else {
            host = r->host_gpu + (c.at - r->base);
            room = r->base + size - c.at;
            if (host != c.host) g_far_moved.fetch_add(1, std::memory_order_relaxed), what = "the run moved";
            else if (room > c.room) g_far_grew.fetch_add(1, std::memory_order_relaxed), what = "the run grew";
            else if (room < c.room) g_far_shrank.fetch_add(1, std::memory_order_relaxed), what = "the run shrank";
        }
        // The directory's answer now (xs_raw_window.cpp refresh: a page of a home is read at raw_home + home_offset)
        // for each 64 KiB page of the room against the direct view, and whether the title has pages past the room.
        if (r && !what) {
            for (uint64_t a = c.at; a < c.at + c.room; a = (a | 65535) + 1) {
                xl_mem_info q{};
                uint64_t dir = 0;
                const bool known = xl_mem_query((void*)a, &q);
                if (known && q.page != ~0u && q.section && q.home) {
                    host::ID3D12Resource* h = paged::raw_home(q.home);
                    dir = h ? h->GetGPUVirtualAddress() + q.home_offset : 0;
                } else if (known && (q.state == XL_MEM_AT_PRIVATE || (q.state == XL_MEM_AT_ALIAS && q.page == ~0u && q.here))) {
                    const uint64_t source = (uintptr_t)q.here;
                    const Region* p = mem::pinned_region(source, 1, false);
                    if (p && (p->kind == kRegionBar || p->kind == kRegionPinned))
                        dir = p->buffer->GetGPUVirtualAddress() + p->buffer_offset + (source - p->base);
                    else
                        dir = 1;   // the directory has no row here
                } else {
                    g_far_dir_other.fetch_add(1, std::memory_order_relaxed);
                    if (g_far_other_said.fetch_add(1, std::memory_order_relaxed) < 16)
                        xl::log("d3d12_xs root far check: a room page the check does not resolve: title %#llx (+%#llx), "
                                "known %d state %u cls %u page %#x home %u section %p here %p, region kind %u base %#llx "
                                "size %#llx", (unsigned long long)c.at, (unsigned long long)(a - c.at), known, q.state,
                                q.cls, q.page, q.home, q.section, q.here, r->kind, (unsigned long long)r->base,
                                (unsigned long long)region_size(r));
                    continue;
                }
                if (dir == c.host + (a - c.at)) {
                    g_far_dir_same.fetch_add(1, std::memory_order_relaxed);
                } else {
                    g_far_dir_differs.fetch_add(1, std::memory_order_relaxed);
                    if (g_far_check_said.fetch_add(1, std::memory_order_relaxed) < 48)
                        xl::log("d3d12_xs root far check: the directory differs from the direct view inside the room: "
                                "title %#llx (+%#llx), direct %#llx, directory %#llx (home %u +%#llx, state %u, cls %u, "
                                "page %#x, here %p), region kind %u base %#llx size %#llx",
                                (unsigned long long)c.at, (unsigned long long)(a - c.at),
                                (unsigned long long)(c.host + (a - c.at)), (unsigned long long)dir, q.home,
                                (unsigned long long)q.home_offset, q.state, q.cls, q.page, q.here, r->kind,
                                (unsigned long long)r->base, (unsigned long long)region_size(r));
                }
            }
        }
        if (what && g_far_check_said.fetch_add(1, std::memory_order_relaxed) < 32)
            xl::log("d3d12_xs root far check: %s: title %#llx, bind host %#llx room %llu, submission host %#llx room %llu "
                    "(frame %llu)", what, (unsigned long long)c.at, (unsigned long long)c.host, (unsigned long long)c.room,
                    (unsigned long long)host, (unsigned long long)room, (unsigned long long)counters.frames.load());
    }
}
// A signature change (another host signature): its far parameters are zero until their views are bound.
static void root_far_zero(List* l, bool compute, const RootSignature* root) {
    l->far_bound[compute] = 0;   // (rootfar2) nothing bound under the new host signature yet
    if (!root || !root->far_mask || !root_far_side(compute)) return;
    static const uint32_t zero[3] = {};
    for (uint64_t m = root->far_mask; m; m &= m - 1) {
        hs::constants(l, compute, root->far_param[std::countr_zero(m)], 3, zero, 0);
        g_far_zeroed.fetch_add(1, std::memory_order_relaxed);
    }
}
// (rootfar2, Fable audit of rootfar finding 1) A draw whose pipeline routes a root view the title has not bound under
// the current HOST signature: its far constants were zeroed at the signature change (root_far_zero), so every read would
// go through the directory at title address 0 + o, and the host root view itself is undefined after a signature change
// (D3D12). Counted by whether the title bound that parameter earlier in the list (under another signature) or never;
// XL_ROOT_FAR_UNBOUND=run lets such draws run as before (diagnosis); default: left out by name.
static std::atomic<uint64_t> g_far_unbound[2][2];   // [compute][bound earlier in the list]
static std::atomic<uint64_t> g_far_unbound_said;
bool root_far_unbound(List* l, bool compute) {
    static const bool run = [] {
        wchar_t v[8];
        return GetEnvironmentVariableW(L"XL_ROOT_FAR_UNBOUND", v, 8) && !lstrcmpiW(v, L"run");   // run: routed draws with an unbound root view run (diagnosis)
    }();
    const uint64_t missing = l->far_need[compute] & ~l->far_bound[compute];
    const bool earlier = (missing & l->far_ever[compute]) != 0;
    g_far_unbound[compute][earlier].fetch_add(1, std::memory_order_relaxed);
    if (g_far_unbound_said.fetch_add(1, std::memory_order_relaxed) < 24) {
        const Pipeline* p = compute ? l->compute_pipeline : l->graphics_pipeline;
        if (p && p->base) p = p->base;
        xl::log("d3d12_xs root view past its run not bound: %s pipeline %016llx routes root parameters %016llx, bound "
                "under this host signature %016llx, bound earlier in the list %016llx (frame %llu)%s",
                compute ? "compute" : "graphics", p ? (unsigned long long)(p->key ? p->key : p->graphics_key) : 0ull,
                (unsigned long long)l->far_need[compute], (unsigned long long)l->far_bound[compute],
                (unsigned long long)l->far_ever[compute], (unsigned long long)counters.frames.load(),
                run ? " (XL_ROOT_FAR_UNBOUND=run: it runs)" : ": left out");
    }
    if (run) return true;
    static const uint16_t verdict = xsb::verdict("root view past its run not bound under the host signature");
    ++g_skipped_by_verdict[verdict & 511];
    ++l->calls.standin_draws;
    return false;
}
void root_far_log() {
    if (g_far_check)
        xl::log("d3d12_xs root far check (XL_ROOT_FAR_CHECK=1): routed binds checked at submission %llu; the run moved %llu, "
                "grew %llu, shrank %llu, no region %llu; not kept (more than %u in a recording) %llu; room pages where the "
                "directory names the direct view's bytes %llu, other bytes %llu, not a home page %llu",
                g_far_checked.load(), g_far_moved.load(), g_far_grew.load(), g_far_shrank.load(), g_far_gone.load(),
                kFarChecks, g_far_check_full.load(), g_far_dir_same.load(), g_far_dir_differs.load(), g_far_dir_other.load());
    xl::log("d3d12_xs root views past their run not bound under the host signature (rootfar2): graphics draws %llu "
            "(bound earlier in the list %llu), compute %llu (%llu)",
            g_far_unbound[0][0].load() + g_far_unbound[0][1].load(), g_far_unbound[0][1].load(),
            g_far_unbound[1][0].load() + g_far_unbound[1][1].load(), g_far_unbound[1][1].load());
    xl::log("d3d12_xs root views past their run (translator 132, XL_ROOT_FAR): derived signatures with far parameters %llu, "
            "without %llu; far parameters zeroed at a signature change %llu; pipelines refused (no root dwords left) "
            "graphics %llu, compute %llu; binds owned / pinned / paged / BAR / unresolved %llu / %llu / %llu / %llu / %llu, "
            "with less than 64 KiB of room %llu, the same values again (not given) %llu",
            g_far_signatures[1].load(), g_far_signatures[0].load(), g_far_zeroed.load(), g_far_refused[0].load(),
            g_far_refused[1].load(), counters.total[offsetof(ListCalls, root_far_binds) / 4].load(),
            counters.total[offsetof(ListCalls, root_far_binds) / 4 + 1].load(),
            counters.total[offsetof(ListCalls, root_far_binds) / 4 + 2].load(),
            counters.total[offsetof(ListCalls, root_far_binds) / 4 + 3].load(),
            counters.total[offsetof(ListCalls, root_far_binds) / 4 + 4].load(),
            counters.total[offsetof(ListCalls, root_far_small) / 4].load(),
            counters.total[offsetof(ListCalls, root_far_same) / 4].load());
}
#define XS_ROOT_VIEW(name, kind, writable, graphics, cbv)                                                                   \
    static void D3DAPI name(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS at) {                    \
        List* l = L(list);                                                                                                  \
        l->calls.root_binds++;                                                                                              \
        if (writable && index < 16) l->taint_root_uav[!graphics][index] = at;   /* (eitaint: the title's address) */        \
        const RootSignature* root = graphics ? l->root_graphics : l->root_compute;                                          \
        if (root && root->global_param != 0xff && index >= root->global_param) return;                                      \
        uint64_t room = 0;                                                                                                  \
        uint64_t address = at ? host_address(l, at, &room, !g_root_view_zero) : 0;                                          \
        /* (translator 132) a root SRV with a far parameter: the region's kind for the counters, -1 unresolved */          \
        const bool far_view = !cbv && !writable && root && index < 64 && (root->far_mask >> index & 1) && root_far_side(!graphics); \
        int far_kind = address ? last_region_kind(l) : -1;                                                                   \
        if (graphics && !cbv && !writable && address && root_view_gather_on())                                         \
            if (const uint64_t copy = root_view_gather(at)) address = copy, room = 0;   /* (far: all through the directory) */ \
        if (!address || (cbv ? (address & 255) : (address & 3))) {                                                          \
            address = root_view_placeholder(l, !graphics, cbv ? 0 : writable ? 2 : 1, index, at, address, writable);       \
            far_kind = -1;                                                                                                  \
        } else if (l->root_placeholders[!graphics] && index < 64) {                                                         \
            l->root_placeholders[!graphics] &= ~(1ull << index);   /* this parameter is the title's memory again */         \
            l->root_memo[!graphics] = 0;                                                                                    \
            (graphics ? l->root_zero_graphics : l->root_zero_compute) = l->root_placeholders[!graphics] != 0;               \
        }                                                                                                                   \
        if (g_dred_markers && index < 64)                                                                                   \
            roots(l, !graphics).args[index] = {address, 0, at};                                                             \
        if (l->windowed) windows_root_view(l, !graphics, index, address);   /* (heap-indexing signatures: kept) */          \
        hs::view(l, !graphics, kind, index, address);                                                                       \
        if (far_view) root_far_bind(l, !graphics, root, index, at, room, far_kind);                                              \
        if (far_view && far_kind >= 0) root_far_check_bind(l, at, address, room);                                                \
    }
XS_ROOT_VIEW(set_compute_cbv, kParamCbv, false, false, true)
XS_ROOT_VIEW(set_graphics_cbv, kParamCbv, false, true, true)
XS_ROOT_VIEW(set_compute_srv, kParamSrv, false, false, false)
XS_ROOT_VIEW(set_graphics_srv, kParamSrv, false, true, false)
XS_ROOT_VIEW(set_compute_uav, kParamUav, true, false, false)
XS_ROOT_VIEW(set_graphics_uav, kParamUav, true, true, false)

static void D3DAPI set_index_buffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    List* l = L(list);
    l->calls.index_buffers++;
    if (!view) {
        l->index_unbacked = false;
        hs::index(l, nullptr);
        return;
    }
    host::D3D12_INDEX_BUFFER_VIEW v;
    uint64_t room = 0;
    v.BufferLocation = host_address(l, view->BufferLocation, &room);
    // Clamped to the region (a paged region ends where the next page is stored elsewhere): past it the host reads 0.
    v.SizeInBytes = view->SizeInBytes <= room ? view->SizeInBytes : (UINT)room;
    v.Format = (host::DXGI_FORMAT)view->Format;
    // Indexed draws with an index buffer that is not backed yet are left out (counted): reading no indices draws
    // nothing anyway, and what the host does with a draw without one is the driver's business.
    l->index_unbacked = !v.BufferLocation;
    if (v.BufferLocation) {
        hs::index(l, &v);
    }
}

static void D3DAPI set_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count,
                                      const D3D12_VERTEX_BUFFER_VIEW* views) {
    List* l = L(list);
    l->calls.vertex_buffers += count;
    if (!views) {
        hs::vertex(l, start, count, nullptr);
        return;
    }
    host::D3D12_VERTEX_BUFFER_VIEW v[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    if (count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
        count = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    }
    bool unbacked = false;
    for (UINT i = 0; i < count; i++) {
        uint64_t room = 0;
        v[i].BufferLocation = views[i].BufferLocation ? host_address(l, views[i].BufferLocation, &room) : 0;
        v[i].SizeInBytes = v[i].BufferLocation ? (views[i].SizeInBytes <= room ? views[i].SizeInBytes : (UINT)room) : 0;
        v[i].StrideInBytes = views[i].StrideInBytes;
        unbacked |= views[i].BufferLocation && !v[i].BufferLocation;
    }
    l->vertex_unbacked = unbacked;   // (a null view of the host reads zeros)
    hs::vertex(l, start, count, v);
}

// Render target and depth handles are addresses of entries in the title's heaps; the host's are the same indices.
static inline host::D3D12_CPU_DESCRIPTOR_HANDLE host_view(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    DescriptorHeap* heap = heap_of(handle.ptr);
    return {heap ? heap->host_cpu + (SIZE_T)heap_index(heap, handle.ptr) * heap->host_increment : 0};
}

static void D3DAPI set_render_targets(ID3D12GraphicsCommandList* list, UINT count,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL single_range,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    List* l = L(list);
    l->calls.render_targets++;
    host::D3D12_CPU_DESCRIPTOR_HANDLE t[8], d{};
    if (count > 8) {
        count = 8;
    }
    if (single_range && count) {
        t[0] = host_view(targets[0]);
    } else {
        for (UINT i = 0; i < count; i++) {
            t[i] = host_view(targets[i]);
        }
    }
    if (depth) {
        d = host_view(*depth);
    }
    XS_LIST_NOTE(l->h, "OMSetRenderTargets", nullptr, nullptr, count * 2 + (depth ? 1 : 0));
    hs::targets(l, count, count ? t : nullptr, single_range, depth ? &d : nullptr);
}

// The stencil part of a clear of a D16_UNORM_S8_UINT depth view: a clear of its stencil home (xs_twin.cpp; made here
// if it has none yet: the stencil plane is written) over the view's mip and slices, as a render target (R8_UINT: the
// integer value as given). The home leaves DIRECT_QUEUE_COMMON for RENDER_TARGET around it. The RTV is written into a
// private CPU heap under a lock and read by the host at the call (CPU descriptors of clears are not kept by the list).
static bool stencil_clear(List* l, D3D12_CPU_DESCRIPTOR_HANDLE view, UINT8 stencil, UINT rect_count, const D3D12_RECT* rects) {
    DsvStencilTarget target;
    if (l->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !d16s8_dsv_target(view.ptr, &target) || !target.r || !target.count) {
        return false;
    }
    host::ID3D12Resource* home = twin_stencil(target.r);
    if (!home) {
        return false;
    }
    static SRWLOCK lock = SRWLOCK_INIT;
    static host::ID3D12DescriptorHeap* heap;
    AcquireSRWLockExclusive(&lock);
    if (!heap) {
        host::D3D12_DESCRIPTOR_HEAP_DESC hd{host::D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, host::D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(g_host.device->CreateDescriptorHeap(&hd, __uuidof(host::ID3D12DescriptorHeap), (void**)&heap))) {
            heap = nullptr;
            ReleaseSRWLockExclusive(&lock);
            return false;
        }
    }
    TwinRange x{target.mip, 1, target.first, target.count, false, true};
    const host::D3D12_BARRIER_SYNC all = host::D3D12_BARRIER_SYNC_ALL, rt = host::D3D12_BARRIER_SYNC_RENDER_TARGET;
    host::D3D12_TEXTURE_BARRIER b{};
    b.SyncBefore = all;
    b.AccessBefore = kTwinAny;
    b.SyncAfter = rt;
    b.AccessAfter = host::D3D12_BARRIER_ACCESS_RENDER_TARGET;
    b.LayoutBefore = host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON;
    b.LayoutAfter = host::D3D12_BARRIER_LAYOUT_RENDER_TARGET;
    b.pResource = home;
    b.Subresources = twin_subresources(x);
    add_texture(l, b);
    work(l);
    host::D3D12_RENDER_TARGET_VIEW_DESC v{};
    v.Format = host::DXGI_FORMAT_R8_UINT;
    v.ViewDimension = host::D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray.MipSlice = target.mip;
    v.Texture2DArray.FirstArraySlice = target.first;
    v.Texture2DArray.ArraySize = target.count;
    const host::D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    g_host.device->CreateRenderTargetView(home, &v, rtv);
    const float value[4] = {(float)stencil, (float)stencil, (float)stencil, (float)stencil};
    l->h->ClearRenderTargetView(rtv, value, rect_count, rects);
    ReleaseSRWLockExclusive(&lock);
    std::swap(b.SyncBefore, b.SyncAfter);
    std::swap(b.AccessBefore, b.AccessAfter);
    std::swap(b.LayoutBefore, b.LayoutAfter);
    add_texture(l, b);
    twin_counters.stencil_clears.fetch_add(1, std::memory_order_relaxed);
    return true;
}

static void D3DAPI clear_depth(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE view, D3D12_CLEAR_FLAGS flags,
                               FLOAT depth, UINT8 stencil, UINT rect_count, const D3D12_RECT* rects) {
    L(list)->calls.clears++;
    const host::D3D12_CPU_DESCRIPTOR_HANDLE h = host_view(view);
    if ((flags & D3D12_CLEAR_FLAG_STENCIL) && d16s8_dsv_stencilless(view.ptr)) {
        // The depth view of a D16_UNORM_S8_UINT texture: the host's depth has no stencil plane (xs_resource.cpp
        // host_format). Its stencil home (xs_twin.cpp) takes the stencil part; without one it is left out (counted).
        if (!stencil_clear(L(list), view, stencil, rect_count, rects)) {
            d16s8_counters.stencil_clears.fetch_add(1, std::memory_order_relaxed);
        }
        flags = (D3D12_CLEAR_FLAGS)(flags & ~D3D12_CLEAR_FLAG_STENCIL);
        if (!flags) {
            d16s8_counters.clears_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    work(L(list));
    XS_LIST_NOTE(H(list), "ClearDepthStencilView", nullptr, nullptr, flags);
    H(list)->ClearDepthStencilView(h, (host::D3D12_CLEAR_FLAGS)flags, depth, stencil, rect_count, rects);
}
static void D3DAPI clear_target(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT color[4],
                                UINT rect_count, const D3D12_RECT* rects) {
    L(list)->calls.clears++;
    work(L(list));
    XS_LIST_NOTE(H(list), "ClearRenderTargetView", nullptr, nullptr, rect_count);
    H(list)->ClearRenderTargetView(host_view(view), color, rect_count, rects);
}

static void D3DAPI discard(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, const D3D12_DISCARD_REGION* region) {
    if (host::ID3D12Resource* h = host_of(resource)) {
        host::D3D12_DISCARD_REGION narrowed;
        const Resource* r = static_cast<const Resource*>(resource);
        if (region && is_d16s8(r)) {
            // D16_UNORM_S8_UINT: the host texture has plane 0 only (xs_resource.cpp host_format)
            narrowed = *(const host::D3D12_DISCARD_REGION*)region;
            const uint32_t planes0 = plane0_subresources(r);
            if (narrowed.FirstSubresource >= planes0) {
                d16s8_counters.discards_dropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (narrowed.FirstSubresource + narrowed.NumSubresources > planes0) {
                narrowed.NumSubresources = planes0 - narrowed.FirstSubresource;
            }
            region = (const D3D12_DISCARD_REGION*)&narrowed;
        }
        work(L(list));
        XS_LIST_NOTE(H(list), "DiscardResource", h, nullptr, 0);
        H(list)->DiscardResource(h, (const host::D3D12_DISCARD_REGION*)region);
    }
}

// Queries: the host's, with the console's kinds mapped to the host's (see host_query_heap_type).
host::D3D12_QUERY_HEAP_TYPE host_query_heap_type(uint32_t type);
static inline host::D3D12_QUERY_TYPE host_query_type(D3D12_QUERY_TYPE type) {
    return (unsigned)type <= 7 ? (host::D3D12_QUERY_TYPE)type : host::D3D12_QUERY_TYPE_TIMESTAMP;
}
static void D3DAPI begin_query(ID3D12GraphicsCommandList* list, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    L(list)->calls.other++;
    work(L(list));
    H(list)->BeginQuery(static_cast<QueryHeap*>(heap)->h, host_query_type(type), index);
    if (host_query_type(type) != host::D3D12_QUERY_TYPE_TIMESTAMP) L(list)->shadow.queries_open++;   // (no cut until its End)
}
static void D3DAPI end_query(ID3D12GraphicsCommandList* list, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    L(list)->calls.other++;
    work(L(list));
    H(list)->EndQuery(static_cast<QueryHeap*>(heap)->h, host_query_type(type), index);
    if (host_query_type(type) != host::D3D12_QUERY_TYPE_TIMESTAMP && L(list)->shadow.queries_open) L(list)->shadow.queries_open--;
}
static void D3DAPI resolve_query_data(ID3D12GraphicsCommandList* list, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type,
                                      UINT first, UINT count, ID3D12Resource* dest, UINT64 offset) {
    Resource* to = static_cast<Resource*>(dest);
    L(list)->calls.copies++;
    if (!to || !to->h) {
        L(list)->calls.unresolved_addresses++;   // a placed buffer of title memory: not bound yet
        return;
    }
    work(L(list));
    H(list)->ResolveQueryData(static_cast<QueryHeap*>(heap)->h, host_query_type(type), first, count, to->h,
                              offset + base_offset(to));
}

// ExecuteIndirect: the host's, when the records hold no addresses and the argument buffer has a host buffer.
template<bool profile>
static void D3DAPI execute_indirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT max_count,
                                    ID3D12Resource* arguments, UINT64 arguments_offset, ID3D12Resource* count,
                                    UINT64 count_offset) {
    List* l = L(list);
    CommandSignature* s = static_cast<CommandSignature*>(signature);
    TaintGuard taint(l, s && s->dispatch);   // (eitaint: an ExecuteIndirect left out is a producer left out too)
    if (s && s->dispatch) trace_raw_arguments(l);
    Resource* a = static_cast<Resource*>(arguments);
    Resource* c = static_cast<Resource*>(count);
    const uint8_t state = s && s->dispatch ? l->compute : l->graphics;
    if (state != kRun) {
        if (state == kSkipPending) {
            l->calls.pending_draws++;
        } else {
            l->calls.standin_draws++;
            const uint16_t verdict = s && s->dispatch ? l->compute_verdict : l->graphics_verdict;
            g_skipped_by_verdict[list_skip_verdict(state, verdict) & 511]++;
        }
        return;
    }
    windows_ready(l, s && s->dispatch);
    if (!(s && s->dispatch) && l->failed_tables[0] && failed_table_verdict(l, false)) return;
    if (!(s && s->dispatch) && !root_views_ok(l, false)) return;
    if ((s && s->dispatch && !allow_compute_views(l)) || !bind_global_window(l, s && s->dispatch)) return;
    if (s && s->carries_addresses) {
        // Records with buffer addresses (root views, vertex or index buffer views): title addresses the host GPU cannot
        // use, and no translation of them yet. Left out by name (audit rootview NIT; before: only an unresolved count).
        static const uint16_t verdict =
            xsb::verdict("ExecuteIndirect whose records carry title addresses (root, vertex or index buffer views)");
        ++l->calls.standin_draws;
        ++g_skipped_by_verdict[verdict & 511];
        l->calls.unresolved_addresses++;
        return;
    }
    if (!s || !s->h || !a || !a->h || (c && !c->h)) {
        l->calls.unresolved_addresses++;
        return;
    }
    const uint64_t arg_base = base_offset(a), count_base = c ? base_offset(c) : 0;
    if (a->dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !argument_range(a->width, a->h->GetDesc().Width, arg_base, arguments_offset, max_count, s->stride) ||
        (c && (c->dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
               !argument_range(c->width, c->h->GetDesc().Width, count_base, count_offset, 1, sizeof(UINT))))) {
        l->calls.unresolved_addresses++;
        static std::atomic<unsigned> refused;
        if (refused.fetch_add(1, std::memory_order_relaxed) < 8)
            xl::log("d3d12_xs: ExecuteIndirect outside a buffer, offset %llu records %u stride %u count offset %llu",
                    arguments_offset, max_count, s->stride, count_offset);
        return;
    }
    if (s->dispatch && !allow_d16_views(l)) return;
    // eitaint: the record (and count) as title ranges; one whose producer was left out is left out too (before the last
    // gate, which registers submission checks only for commands that are issued)
    const uint64_t lo = a->address ? a->address + arguments_offset : 0;
    const uint64_t hi = lo ? lo + uint64_t(s->stride) * (max_count ? max_count : 1) : 0;
    const uint64_t clo = c && c->address ? c->address + count_offset : 0, chi = clo ? clo + sizeof(UINT) : 0;
    if (ei_taint_check(l, s->dispatch, lo, hi, clo, chi)) return;
    if (!typed_views_ok(l, s->dispatch)) return;   // (the last gate: audit S3)
    ei_reads_note(l, lo, hi, clo, chi);   // (R1b: only what reaches the host, audit N5 of eitaint)
    if (s->dispatch && l->alias_params) ring_use_aliases(l);
    taint.ran = true;
    (s->dispatch ? l->calls.dispatches : l->calls.draws)++;
    work(l);
    uint32_t sample;
    if constexpr (profile) sample = timing_program_begin(l, s->dispatch);
    if (g_dred_markers) {
        dred_marker(l, s->dispatch, max_count, s->stride, 0, host::D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT);
        auto& op = static_cast<std::vector<JournalOp>*>(l->dred_journal)->back();
        op.argument = (uintptr_t)a->h;
        op.arg_offset = arguments_offset + arg_base;
        op.count_buffer = c ? (uintptr_t)c->h : 0;
        op.count_offset = c ? count_offset + count_base : 0;
        if (op.key && op.key == watch_program() && s->dispatch && max_count == 1 && s->stride == 12 &&
            a->address && arguments_offset <= UINT64_MAX - a->address)
            op.dispatch_arg_address = a->address + arguments_offset;
    }
    l->h->ExecuteIndirect(s->h, max_count, a->h, arguments_offset + arg_base, c ? c->h : nullptr,
                          c ? count_offset + count_base : 0);
    if constexpr (profile) timing_program_end(l, sample);
}

// Markers and hints that mean nothing to the host GPU: accepted, counted, not passed on.
static void D3DAPI marker(ID3D12GraphicsCommandList* list, UINT, const void*, UINT) { L(list)->calls.other++; }
static void D3DAPI end_event(ID3D12GraphicsCommandList* list) { L(list)->calls.other++; }
static void D3DAPI nop_x(ID3D12GraphicsCommandList*, UINT) {}
static void D3DAPI kickoff(ID3D12GraphicsCommandList*) {}
static UINT64 D3DAPI list_hint(ID3D12GraphicsCommandList*, UINT64, UINT64) { return 0; }
// SyncTopOfPipeX / SyncBottomOfPipeX (docs: D3D12XBOX_SYNC_FLAGS). Two kinds of request in one mask:
// - cache operations (instruction, scalar, vector, GL1, GL2, metadata cache invalidates and writebacks, color/depth
//   block flushes and invalidates): the host driver keeps its caches coherent at its own barriers; nothing to record.
// - waits for work: CS / VS / PS partial flush, stream-out flush, IDLE, CPDMA sync. The title orders memory it
//   addresses directly (no resource, so no resource barrier) with them; the host equivalent is a global barrier from
//   everything before to everything after, with unordered-access and copy writes made visible. Given only when host
//   work was recorded since the last barrier or sync (otherwise there is nothing to wait for), and batched with the
//   barriers around it.
static const uint32_t kSyncWaitFlags = D3D12XBOX_SYNC_FLAG_CS_PARTIAL_FLUSH | D3D12XBOX_SYNC_FLAG_VS_PARTIAL_FLUSH |
                                       D3D12XBOX_SYNC_FLAG_PS_PARTIAL_FLUSH | D3D12XBOX_SYNC_FLAG_STREAMOUT_FLUSH |
                                       D3D12XBOX_SYNC_FLAG_IDLE | D3D12XBOX_SYNC_FLAG_SYNC_CPDMA;
static void sync_said(bool top, uint32_t flags, uint32_t control, uint64_t base, uint64_t size) {
    // The first distinct masks, once each (what the title asks for: the barrier table in README).
    static std::atomic<uint64_t> seen[16];
    const uint64_t key = ((uint64_t)flags << 1) | (top ? 1 : 0) | ((uint64_t)control << 33);
    for (auto& k : seen) {
        uint64_t have = k.load(std::memory_order_relaxed);
        if (have == key + 1) {
            return;
        }
        if (!have && k.compare_exchange_strong(have, key + 1)) {
            xl::log("d3d12_xs barriers: Sync%sOfPipeX(flags %#x, control %#x, range %#llx + %#llx): %s", top ? "Top" : "Bottom",
                    flags, control, base, (unsigned long long)size,
                    (flags & kSyncWaitFlags) ? "waits for work: a host global barrier when work was recorded since the last one"
                                             : "cache operations only: nothing for the host");
            return;
        }
        if (have == key + 1) {
            return;
        }
    }
}
static void sync_pipe(List* l, bool top, D3D12XBOX_SYNC_FLAGS flags, D3D12XBOX_SYNC_CONTROL_FLAGS control,
                      D3D12_GPU_VIRTUAL_ADDRESS base, SIZE_T size) {
    l->calls.other++;
    SubmitCounters& s = submit_counters;
    s.sync_pipes.fetch_add(1, std::memory_order_relaxed);
    sync_said(top, (uint32_t)flags, (uint32_t)control, base, size);
    if (!((uint32_t)flags & kSyncWaitFlags)) {
        s.sync_pipe_cache_only.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (l->host_work == l->work_at_sync) {
        s.sync_pipe_no_work.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s.sync_pipe_barriers.fetch_add(1, std::memory_order_relaxed);
    if (g_enhanced == 1) {
        host::D3D12_GLOBAL_BARRIER g{};
        const bool compute = l->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE, copy = l->m_Type == D3D12_COMMAND_LIST_TYPE_COPY;
        g.SyncBefore = g.SyncAfter = copy ? host::D3D12_BARRIER_SYNC_COPY : host::D3D12_BARRIER_SYNC_ALL;
        g.AccessBefore = copy ? host::D3D12_BARRIER_ACCESS_COPY_DEST
                              : (host::D3D12_BARRIER_ACCESS)(host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                                                             host::D3D12_BARRIER_ACCESS_COPY_DEST);
        uint32_t after = host::D3D12_BARRIER_ACCESS_COPY_SOURCE | host::D3D12_BARRIER_ACCESS_COPY_DEST;
        if (!copy) {
            after |= host::D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | host::D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
                     host::D3D12_BARRIER_ACCESS_CONSTANT_BUFFER | host::D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
        }
        if (!compute && !copy) {
            after |= host::D3D12_BARRIER_ACCESS_VERTEX_BUFFER | host::D3D12_BARRIER_ACCESS_INDEX_BUFFER;
        }
        g.AccessAfter = (host::D3D12_BARRIER_ACCESS)after;
        add_global(l, g);
    } else {
        host::D3D12_RESOURCE_BARRIER u{};
        u.Type = host::D3D12_RESOURCE_BARRIER_TYPE_UAV;   // null: every unordered access
        add_legacy(l, u);
    }
    l->work_at_sync = l->host_work;
    barriers_done(l);
}
static void D3DAPI sync_top(ID3D12GraphicsCommandList6* list, D3D12XBOX_SYNC_FLAGS flags, D3D12XBOX_SYNC_CONTROL_FLAGS control,
                            D3D12_GPU_VIRTUAL_ADDRESS base, SIZE_T size) {
    sync_pipe(static_cast<List*>(list), true, flags, control, base, size);
}
static void D3DAPI sync_bottom(ID3D12GraphicsCommandList6* list, D3D12XBOX_SYNC_FLAGS flags,
                               D3D12XBOX_SYNC_CONTROL_FLAGS control, D3D12_GPU_VIRTUAL_ADDRESS base, SIZE_T size) {
    sync_pipe(static_cast<List*>(list), false, flags, control, base, size);
}

static void D3DAPI depth_bounds_x(ID3D12GraphicsCommandList* list, FLOAT low, FLOAT high) {
    hs::depth_bounds(L(list), low, high);
}
static void D3DAPI depth_bounds(ID3D12GraphicsCommandList1* list, FLOAT low, FLOAT high) {
    hs::depth_bounds(static_cast<List*>(list), low, high);
}

// Variable rate shading: the console's values are the PC's. The host takes them where it has tier 1 or more.
static void D3DAPI set_shading_rate(ID3D12GraphicsCommandList5* list, D3D12_SHADING_RATE rate,
                                    const D3D12_SHADING_RATE_COMBINER* combiners) {
    List* l = static_cast<List*>(list);
    l->calls.other++;
    if (g_host.shading_rate_tier) {
        hs::rate(l, (host::D3D12_SHADING_RATE)rate, (const host::D3D12_SHADING_RATE_COMBINER*)combiners);
    }
}
// The order of depth test and pixel shader for pixel shaders that write depth: a performance choice of the console
// GPU (re-Z), no difference in what is drawn. Nothing for the host.
static std::atomic<uint64_t> g_force_z_order, g_sample_masks_not_applied;
static void D3DAPI force_z_order(ID3D12GraphicsCommandList* list, BOOL force) {
    L(list)->calls.other++;
    if (force) {
        g_force_z_order++;
    }
}
// A sample mask per pixel of a 2 x 2 quad (16 bits each). The host has one 32-bit mask in the pipeline and none per
// quad pixel: all ones (what the title passes, and a pipeline's usual mask) is the host's state already; anything
// else is counted and said.
static void D3DAPI sample_mask_x(ID3D12GraphicsCommandList6* list, UINT64 mask) {
    static_cast<List*>(list)->calls.other++;
    if (mask != ~0ull) {
        static std::atomic<long> said;
        g_sample_masks_not_applied++;
        if (said.fetch_add(1) < 4) {
            xl::log("TODO d3d12_xs: OMSetSampleMaskX(%#llx): a quad sample mask other than all samples is not applied "
                    "(host sample masks are pipeline state)",
                    mask);
        }
    }
}
// root_view_<cause> (binds), root_view_refused_<cause> (draws and dispatches left out), root_view_unread (ran with a
// placeholder bound that their pipeline does not read), root_view_null_read (ran reading a null CBV/SRV placeholder,
// XL_ROOT_VIEW_NULL_READONLY), root_view_pipelines (distinct pipelines left out); causes: null, pool, region, misaligned;
// a suffix _cbv, _srv or _uav counts one kind only (root_view_refused_null_uav: left out naming a null root UAV).
// The ran counts are the lists' (added at Close).
static uint64_t root_view_total(size_t offset) { return counters.total[offset / sizeof(uint32_t)].load(); }
static uint64_t root_view_null_reads() {
    return root_view_total(offsetof(ListCalls, draws_null_read)) + root_view_total(offsetof(ListCalls, dispatches_null_read));
}
static uint64_t root_view_test_counter(const char* name) {
    static const char* const causes[kRootCauses] = {"null", "pool", "region", "misaligned"};
    if (!name || strncmp(name, "root_view_", 10)) return ~0ull;
    if (!strcmp(name, "root_view_unread"))
        return root_view_total(offsetof(ListCalls, draws_zero_root)) + root_view_total(offsetof(ListCalls, dispatches_zero_root)) -
               root_view_null_reads();
    if (!strcmp(name, "root_view_null_read")) return root_view_null_reads();
    if (!strcmp(name, "root_view_pipelines")) return g_root_view_pipelines[0].load() + g_root_view_pipelines[1].load();
    const bool refused = !strncmp(name + 10, "refused_", 8);
    const char* cause = name + 10 + (refused ? 8 : 0);
    static const char* const kinds[3] = {"_cbv", "_srv", "_uav"};
    for (unsigned c = 0; c < kRootCauses; c++) {
        const size_t len = strlen(causes[c]);
        if (strncmp(cause, causes[c], len)) continue;
        int only = -1;
        for (int k = 0; k < 3; k++)
            if (!strcmp(cause + len, kinds[k])) only = k;
        if (cause[len] && only < 0) continue;
        uint64_t n = 0;
        for (unsigned side = 0; side < 2; side++)
            for (unsigned k = 0; k < 3; k++)
                if (only < 0 || int(k) == only)
                    n += (refused ? g_root_view_refused[c][k][side] : g_root_view_causes[c][k][side]).load();
        return n;
    }
    return ~0ull;
}
// Every XL_D3D_STATS interval and at exit (log_counters): per cause, binds and draws / dispatches left out by kind and
// side; then the distinct pipelines left out and what ran with placeholders bound. The lead's world measurement reads
// these lines ("d3d12_xs root views ..."), plus one "d3d12_xs root view refusal:" line per pipeline (the first 256).
static void root_view_log() {
    for (unsigned c = 0; c < kRootCauses; c++) {
        char line[600];
        int n = _snprintf_s(line, sizeof line, _TRUNCATE, "d3d12_xs root views bound to a placeholder, %s:", kRootCauseNames[c]);
        for (unsigned side = 0; side < 2; side++)
            for (unsigned k = 0; k < 3; k++)
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %s %llu", side ? "compute" : "graphics",
                                 kRootKindNames[k], g_root_view_causes[c][k][side].load());
        n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, "; read, left out:");
        for (unsigned side = 0; side < 2; side++)
            for (unsigned k = 0; k < 3; k++)
                n += _snprintf_s(line + n, sizeof line - n, _TRUNCATE, " %s %s %llu", side ? "dispatches" : "draws",
                                 kRootKindNames[k], g_root_view_refused[c][k][side].load());
        xl::log("%s", line);
    }
    const uint64_t frames = counters.frames.load();
    const uint64_t null_draws = root_view_total(offsetof(ListCalls, draws_null_read)),
                   null_dispatches = root_view_total(offsetof(ListCalls, dispatches_null_read));
    xl::log("d3d12_xs root views: frames %llu; pipelines left out for a placeholder they read: graphics %llu compute %llu; "
            "ran with a placeholder bound that their pipeline does not read: draws %llu dispatches %llu; ran reading a "
            "null CBV/SRV placeholder (XL_ROOT_VIEW_NULL_READONLY %s): draws %llu dispatches %llu, pipelines "
            "graphics %llu compute %llu%s", frames, g_root_view_pipelines[0].load(), g_root_view_pipelines[1].load(),
            root_view_total(offsetof(ListCalls, draws_zero_root)) - null_draws,
            root_view_total(offsetof(ListCalls, dispatches_zero_root)) - null_dispatches,
            kNullReadonlyNames[g_root_view_null_readonly], null_draws, null_dispatches, g_root_view_null_pipelines[0].load(),
            g_root_view_null_pipelines[1].load(), g_root_view_zero ? " (XL_ROOT_VIEW_ZERO=1: every one ran)" : "");
    root_far_log();
}
void list_log() {
    ei_taint_log();
    uav_ranges_log();
    if (g_dred_markers)
        dred::stats();
    root_view_log();
    for (unsigned i = 0; i < 8; ++i)
        xl::log("d3d12_xs conversions: %s %llu commands (%s)", kTypedReasons[ConvertLog + i],
                counters.total[offsetof(ListCalls, conversion_calls) / 4 + i].load(), g_convert_refuse ? "refuse" : "default");
    xl::log("d3d12_xs list state: SetPixelShaderDepthForceZOrderX(TRUE) %llu (nothing for the host), OMSetSampleMaskX "
            "not applied %llu, console-only topologies set %llu, root constant buffers not on 256 bytes %llu",
            g_force_z_order.load(), g_sample_masks_not_applied.load(), g_console_topologies.load(), g_root_cbv_misaligned.load());
    ring_log();
    windows_log();
    xl::log("d3d12_xs raw UAV aliases: %llu tables bound with aliases (%llu for programs with several raw UAVs), %llu "
            "bound back as the title bound them, %llu dispatches refused", g_raw_alias_binds.load(), g_raw_alias_multi.load(),
            g_raw_alias_restored.load(), g_raw_alias_refused.load());
    xl::log("d3d12_xs volatile raw UAV aliases: %llu dispatches refused for a buffer UAV in a raw SRV slot",
            g_raw_alias_srv_mismatch.load());
    for (unsigned i = 2; i < unsigned(RawUav::Count); ++i)
        xl::log("d3d12_xs raw UAV refused: %llu %s", g_raw_uav_refusals[i].load(), kRawUavReason[i]);
    xl::log("d3d12_xs conditional float texture tables: %llu served, %llu refused", g_float_input_served.load(), g_float_input_refused.load());
    xl::log("d3d12_xs compute tables bound shorter than their program reads (dispatches left out): %llu (by the signature's read "
            "span, programs of more than 8 view tables: %llu); tables whose span passed the heap's end: compute cut there %llu "
            "(dispatches left out for reading past it %llu), binds refused: graphics %llu, compute (XL_TABLE_HEAP_END=refuse) %llu",
            g_table_extent_short.load(), g_table_extent_wide.load(), g_table_heap_end_cut.load(), g_table_heap_end_short.load(),
            g_table_heap_end_refused[0].load(), g_table_heap_end_refused[1].load());
    xl::log("d3d12_xs typed views: %llu dispatches selected twins (%llu with float); refused unproven %llu, SRV float/uint %llu/%llu, "
            "UAV float/uint %llu/%llu, volume %llu, capacity (32,768 words) %llu, no check memory %llu, constant %llu, outside table %llu; "
            "outside table served %llu (%llu programs, XL_TYPED_INDEXED=%s; open exactness gap); "
            "%llu check blocks alive (%llu bytes), %llu rewrites refused; commands with a title null SRV matched to "
            "the wanted class %llu (title null SRVs written %llu)",
            g_channel_class_binds.load(), g_channel_class_float.load(), g_typed_refusals[TypedUnproven].load(),
            g_typed_refusals[TypedSrvFloat].load(), g_typed_refusals[TypedSrvUint].load(), g_typed_refusals[TypedUavFloat].load(),
            g_typed_refusals[TypedUavUint].load(), g_typed_refusals[TypedVolumeUint].load(), g_typed_refusals[TypedCapacity].load(), g_typed_refusals[TypedCheckMemory].load(),
            g_typed_refusals[TypedConstant].load(), g_typed_refusals[TypedUnresolved].load(),
            counters.total[offsetof(ListCalls, typed_unchecked) / sizeof(uint32_t)].load(), g_typed_indexed_programs.load(), g_typed_indexed_refuse ? "refuse" : "unset (served)",
            g_typed_check_blocks.load(), g_typed_check_blocks.load() * sizeof(TypedChecks),
            g_typed_rewrites.load(), g_title_null_served.load(), g_title_null_srvs.load());
    xl::log("d3d12_xs typed views, graphics (translator 106 twins): %llu draws selected twins (%llu with a float bit); of the "
            "refusals above graphics: unproven %llu, SRV float/uint %llu/%llu, UAV float/uint %llu/%llu, capacity %llu, "
            "no check memory %llu, constant %llu, outside table %llu, packed atomic %llu, R32_UINT %llu, exact capacity %llu",
            counters.total[offsetof(ListCalls, channel_class_draws) / sizeof(uint32_t)].load(),
            counters.total[offsetof(ListCalls, channel_class_draws_float) / sizeof(uint32_t)].load(),
            g_typed_refusals_graphics[TypedUnproven].load(), g_typed_refusals_graphics[TypedSrvFloat].load(),
            g_typed_refusals_graphics[TypedSrvUint].load(), g_typed_refusals_graphics[TypedUavFloat].load(),
            g_typed_refusals_graphics[TypedUavUint].load(), g_typed_refusals_graphics[TypedCapacity].load(),
            g_typed_refusals_graphics[TypedCheckMemory].load(), g_typed_refusals_graphics[TypedConstant].load(),
            g_typed_refusals_graphics[TypedUnresolved].load(), g_typed_refusals_graphics[TypedPackedAtomic].load(),
            g_typed_refusals_graphics[TypedR32Texel].load(), g_typed_refusals_graphics[TypedExactCapacity].load());
    xl::log("d3d12_xs exact 2D views: packed atomic %llu, R32_UINT %llu, capacity (128 words) %llu commands refused at recording, "
            "%llu bytes in live checks",
            g_typed_refusals[TypedPackedAtomic].load(), g_typed_refusals[TypedR32Texel].load(), g_typed_refusals[TypedExactCapacity].load(),
            g_exact_texture_lists.load() * sizeof(TypedChecks::ExactWords));
    for (unsigned format = 0; format < _countof(g_volume_packing_formats); ++format)
        if (const auto n = g_volume_packing_formats[format].load())
            xl::log("d3d12_xs volume packing refused: %llu %s (%u%s)", n, volume_format_name(format), format, volume_format_refusal(format));
    for (unsigned why = 0; why < VolumeBadCount; ++why)
        for (unsigned format = 0; format < 256; ++format)
            if (const auto n = g_volume_bad[why][format].load())
                xl::log("d3d12_xs volume bad slot: %llu %s (%u): %s", n, volume_format_name(format), format, kVolumeBad[why]);
    xl::log("d3d12_xs null Texture3D UAVs written: %llu of the title (stores discarded: proven), %llu of the layer (no proof)",
            title_null_volumes(), layer_null_volumes());
    xl::log("d3d12_xs d16 stores: %llu proven; execution checks %llu, rewritten %llu, incompatible %llu",
            g_d16_proven.load(), g_d16_exec_checked.load(), g_d16_exec_rewritten.load(), g_d16_exec_lost.load());
    xl::log("d3d12_xs d16 checks: %llu recordings exceeded inline capacity, %llu pooled blocks live (%llu bytes)",
            g_d16_overflow_recordings.load(), g_d16_overflow_lists.load(), g_d16_overflow_lists.load() * sizeof(D16Checks));
    for (unsigned i = 0; i < D16Ready; ++i)
        if (const auto n = g_d16_refused[i].load()) xl::log("d3d12_xs d16 refused: %llu %s", n, kD16Why[i]);
    for (const auto& row : g_d16_programs) {
        const uint64_t key = row.key.load();
        if (!key) break;
        char why[512];
        size_t used = 0;
        uint64_t skipped = 0;
        why[0] = 0;
        for (unsigned i = 0; i < D16Ready; ++i) {
            const uint64_t n = row.refused[i].load();
            if (!n) continue;
            skipped += n;
            const int k = snprintf(why + used, sizeof why - used, "%s%s %llu", used ? ", " : "", kD16Why[i], n);
            if (k > 0) used = (std::min)(used + (size_t)k, sizeof why - 1);
        }
        const double frames = (double)(counters.frames.load() ? counters.frames.load() : 1);
        xl::log("d3d12_xs d16 program %016llx dispatches: %llu accepted, %llu skipped (%.2f / %.2f per frame; %s); %llu "
                "entries changed type before execution (their lists left out)", key, row.accepted.load(), skipped,
                row.accepted.load() / frames, skipped / frames, used ? why : "none", row.lost.load());
    }
    if (const auto n = g_d16_programs_full.load()) xl::log("d3d12_xs d16 programs past the 64 counted: %llu events", n);
    if (g_dred_markers) {
        AcquireSRWLockShared(&g_d16_diag_lock);
        for (size_t i = 0; i < g_d16_diag_count; ++i) {
            const auto& row = g_d16_diagnostics[i];
            xl::log("d3d12_xs d16 program %016llx: %llu dispatches, DXGI format %u kind %u backed %u, %s",
                    row.program, row.count, row.format, row.kind, unsigned(row.backed), kD16Why[row.result]);
        }
        ReleaseSRWLockShared(&g_d16_diag_lock);
        if (const auto n = g_d16_diag_full.load()) xl::log("d3d12_xs d16 diagnostic table full: %llu dispatches", n);
    }
    xl::log("d3d12_xs DispatchX: %llu calls, %llu with thread dimensions (%llu left out: no group size), %llu with "
            "ordered append (dispatched without)",
            g_dispatch_x.load(), g_dispatch_x_threads.load(), g_dispatch_x_no_size.load(), g_dispatch_x_ordered.load());
    allocator_memory_log();
    copy_memory_log();
    root_constants_log();
}

void list_table_init() {
    XS_TODO_FILL(4, allocator_table, D3D12CommandAllocator_Function_Table);
    XS_SET(4, allocator_table, allocator_table.Reset, allocator_reset);
    XS_SET(4, allocator_table, allocator_table.SetAllocatorCallbackX, allocator_callback);

    XS_TODO_FILL(5, list_table, D3D12GraphicsCommandList8_Function_Table);
    D3D12GraphicsCommandList_Function_Table& t = *(D3D12GraphicsCommandList_Function_Table*)&list_table;
    XS_SET(5, list_table, t.CommandListFunction.GetType, list_type);
    XS_SET(5, list_table, t.Close, list_close);
    XS_SET(5, list_table, t.Reset, list_reset);
    XS_SET(5, list_table, t.ClearState, list_clear_state);
    if (g_world_profile) XS_SET(5, list_table, t.DrawInstanced, draw<true>);
    else XS_SET(5, list_table, t.DrawInstanced, draw<false>);
    if (g_world_profile) XS_SET(5, list_table, t.DrawIndexedInstanced, draw_indexed<true>);
    else XS_SET(5, list_table, t.DrawIndexedInstanced, draw_indexed<false>);
    if (g_world_profile) XS_SET(5, list_table, t.Dispatch, dispatch<true>);
    else XS_SET(5, list_table, t.Dispatch, dispatch<false>);
    if (g_world_profile) XS_SET(5, list_table, t.DispatchX, dispatch_x<true>);
    else XS_SET(5, list_table, t.DispatchX, dispatch_x<false>);
    XS_SET(5, list_table, ((D3D12GraphicsCommandList8_Function_Table*)&list_table)->AllocateFromCommandAllocatorX,
           allocate_from_allocator);
    XS_SET(5, list_table, t.CopyBufferRegion, copy_buffer_region);
    XS_SET(5, list_table, t.CopyMemoryToMemoryX, copy_memory_to_memory_x);
    XS_SET(5, list_table, t.CopyTextureRegion, copy_texture_region);
    XS_SET(5, list_table, t.CopyResource, copy_resource);
    XS_SET(5, list_table, t.ResolveSubresource, resolve_subresource);
    XS_SET(5, list_table, t.IASetPrimitiveTopology, set_topology);
    XS_SET(5, list_table, t.RSSetViewports, set_viewports);
    XS_SET(5, list_table, t.RSSetScissorRects, set_scissors);
    XS_SET(5, list_table, t.OMSetBlendFactor, set_blend_factor);
    XS_SET(5, list_table, t.OMSetStencilRef, set_stencil_ref);
    XS_SET(5, list_table, t.SetPipelineState, set_pipeline);
    XS_SET(5, list_table, t.ResourceBarrier, resource_barrier);
    XS_SET(5, list_table, t.SetDescriptorHeaps, set_descriptor_heaps);
    XS_SET(5, list_table, t.SetComputeRootSignature, set_compute_root_signature);
    XS_SET(5, list_table, t.SetGraphicsRootSignature, set_graphics_root_signature);
    XS_SET(5, list_table, t.SetComputeRootDescriptorTable, set_compute_table);
    XS_SET(5, list_table, t.SetGraphicsRootDescriptorTable, set_graphics_table);
    XS_SET(5, list_table, t.SetComputeRoot32BitConstant, set_compute_constant);
    XS_SET(5, list_table, t.SetGraphicsRoot32BitConstant, set_graphics_constant);
    XS_SET(5, list_table, t.SetComputeRoot32BitConstants, set_compute_constants);
    XS_SET(5, list_table, t.SetGraphicsRoot32BitConstants, set_graphics_constants);
    XS_SET(5, list_table, t.SetComputeRootConstantBufferView, set_compute_cbv);
    XS_SET(5, list_table, t.SetGraphicsRootConstantBufferView, set_graphics_cbv);
    XS_SET(5, list_table, t.SetComputeRootShaderResourceView, set_compute_srv);
    XS_SET(5, list_table, t.SetGraphicsRootShaderResourceView, set_graphics_srv);
    XS_SET(5, list_table, t.SetComputeRootUnorderedAccessView, set_compute_uav);
    XS_SET(5, list_table, t.SetGraphicsRootUnorderedAccessView, set_graphics_uav);
    XS_SET(5, list_table, t.IASetIndexBuffer, set_index_buffer);
    XS_SET(5, list_table, t.IASetVertexBuffers, set_vertex_buffers);
    XS_SET(5, list_table, t.OMSetRenderTargets, set_render_targets);
    XS_SET(5, list_table, t.ClearDepthStencilView, clear_depth);
    XS_SET(5, list_table, t.ClearRenderTargetView, clear_target);
    XS_SET(5, list_table, t.DiscardResource, discard);
    XS_SET(5, list_table, t.BeginQuery, begin_query);
    XS_SET(5, list_table, t.EndQuery, end_query);
    XS_SET(5, list_table, t.ResolveQueryData, resolve_query_data);
    if (g_world_profile) XS_SET(5, list_table, t.ExecuteIndirect, execute_indirect<true>);
    else XS_SET(5, list_table, t.ExecuteIndirect, execute_indirect<false>);
    XS_SET(5, list_table, t.SetMarker, marker);
    XS_SET(5, list_table, t.BeginEvent, marker);
    XS_SET(5, list_table, t.EndEvent, end_event);
    XS_SET(5, list_table, t.OMSetDepthBoundsX, depth_bounds_x);
    XS_SET(5, list_table, t.NopX, nop_x);
    XS_SET(5, list_table, t.CopyTextureRegionX, copy_texture_region_x);
    XS_SET(5, list_table, t.CopyResourceX, copy_resource_x);
    XS_SET(5, list_table, t.KickoffX, kickoff);
    XS_SET(5, list_table, t.DriverHintX, list_hint);
    ((D3D12GraphicsCommandList1_Function_Table*)&list_table)->OMSetDepthBounds = depth_bounds;
    D3D12GraphicsCommandList6_Function_Table& t6 = *(D3D12GraphicsCommandList6_Function_Table*)&list_table;
    XS_SET(5, list_table, ((D3D12GraphicsCommandList7_Function_Table*)&list_table)->Barrier, barrier);
    // The console's variants of calls that exist above, and hints to the console GPU (prefetching, scratch space
    // of its shaders, launch parameters) that the host has no use for.
    XS_SET(5, list_table, t6.ResetX, list_reset_x);
    XS_SET(5, list_table, t6.ResourceBarrierX, resource_barrier_x);
    t6.PrefetchMemoryX = [](ID3D12GraphicsCommandList6*, D3D12_GPU_VIRTUAL_ADDRESS, UINT64, D3D12XBOX_PREFETCH_MEMORY_FLAGS) {};
    t6.PrefetchPipelineStateX = [](ID3D12GraphicsCommandList6*, ID3D12PipelineState*, UINT64,
                                   D3D12XBOX_PREFETCH_PIPELINE_STATE_FLAGS, D3D12XBOX_PREFETCH_MEMORY_FLAGS) {};
    t6.SetShaderScratchSpaceX = [](ID3D12GraphicsCommandList6*, D3D12XBOX_SET_SHADER_SCRATCH_SPACE_FLAGS,
                                   D3D12_GPU_VIRTUAL_ADDRESS, UINT64, UINT) {};
    t6.SetComputeShaderLaunchParametersX = [](ID3D12GraphicsCommandList*,
                                              const D3D12XBOX_COMPUTE_SHADER_LAUNCH_PARAMETERS*) {};
    XS_SET(5, list_table, t6.SyncTopOfPipeX, sync_top);
    XS_SET(5, list_table, t6.SyncBottomOfPipeX, sync_bottom);
    XS_SET(5, list_table, t.SetPixelShaderDepthForceZOrderX, force_z_order);
    XS_SET(5, list_table, ((D3D12GraphicsCommandList5_Function_Table*)&list_table)->RSSetShadingRate, set_shading_rate);
    XS_SET(5, list_table, t6.OMSetSampleMaskX, sample_mask_x);
    sync_list_table_init(&list_table);   // memory values: Write*BitValue*X, Wait*BitValueX
}

}  // namespace xs

extern "C" void XsTestBarrierLog(int on) {
    AcquireSRWLockExclusive(&xs::g_test_log_lock);
    xs::g_test_record_n = 0;
    ReleaseSRWLockExclusive(&xs::g_test_log_lock);
    xs::g_test_log.store(on != 0);
}
extern "C" uint32_t XsTestBarriers(XsBarrierRecord* out, uint32_t max) {
    AcquireSRWLockExclusive(&xs::g_test_log_lock);
    const uint32_t n = xs::g_test_record_n < max ? xs::g_test_record_n : max;
    memcpy(out, xs::g_test_records, n * sizeof *out);
    xs::g_test_record_n = 0;
    ReleaseSRWLockExclusive(&xs::g_test_log_lock);
    return n;
}
extern "C" void* XsTestHostResource(void* resource) {
    return resource ? static_cast<xs::Resource*>(static_cast<ID3D12Resource*>(resource))->h : nullptr;
}
