// d3d12_xs: the device's function table. Each call is translated directly.
#include "xs_float_views.h"
#include "xs_dred_views.h"
#include "xs_range.h"
#include "xs_format_support.h"
#include "xs_cbv_words.h"
#include "xs_buffer_uav.h"
#include "xs_dword_view.h"
#include "xs_todo.h"
#include "xs_cost.h"
#include "xs_translate.h"
#include "xs_framedump.h"
#include "xs_immediate.h"
#include "xl_mem.h"
#include <emmintrin.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <optional>
#include <vector>
#include <unordered_map>

namespace xs {

D3D12Device11_Function_Table device_table;

host::DXGI_FORMAT host_format(DXGI_FORMAT format);
HRESULT resource_create_committed(const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                  uint8_t initial, const D3D12_CLEAR_VALUE*, REFIID, void**);
HRESULT resource_create_placed(uint64_t, const D3D12_RESOURCE_DESC*, uint8_t initial, REFIID, void**);
HRESULT descriptor_heap_create(const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
HRESULT fence_create(UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
HRESULT query_heap_create(const D3D12_QUERY_HEAP_DESC*, REFIID, void**);
HRESULT command_signature_create(const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
HRESULT root_signature_create(const void*, SIZE_T, REFIID, void**);
const char* pixel_depth_override(const D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC&);
HRESULT pipeline_create_graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**, const char* = nullptr);
HRESULT pipeline_create_compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
HRESULT pipeline_create_stream(const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
HRESULT pipeline_offline_compute(const D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE*, REFIID, void**);
HRESULT pipeline_offline_graphics(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE*, REFIID, void**);
HRESULT pipeline_derive(ID3D12PipelineState*, UINT, const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC*, REFIID, void**);
HRESULT queue_create(const D3D12XBOX_COMMAND_QUEUE_DESC*, REFIID, void**);
HRESULT allocator_create(D3D12_COMMAND_LIST_TYPE, REFIID, void**);
HRESULT list_create(const D3D12XBOX_COMMAND_LIST_DESC*, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
HRESULT frame_interval(UINT microseconds, UINT period, D3D12XBOX_FRAME_INTERVAL_FLAGS flags);
HRESULT frame_schedule(D3D12XBOX_FRAME_EVENT_TYPE type, UINT offset, D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAGS flags);
HRESULT frame_wait(D3D12XBOX_FRAME_EVENT_TYPE type, UINT timeout, D3D12XBOX_WAIT_FRAME_OBJECT_LIST* list,
                   D3D12XBOX_WAIT_FRAME_EVENT_FLAGS flags, D3D12XBOX_FRAME_PIPELINE_TOKEN* token);

// The first calls of each kind are written to the log with their arguments: they are how the title's start-up is
// read. After that only the counters move.
#define XS_FIRST(n, ...)                                  \
    do {                                                  \
        static std::atomic<long> said_;                   \
        if (said_.fetch_add(1, std::memory_order_relaxed) < (n)) { \
            xl::log(__VA_ARGS__);                         \
        }                                                 \
    } while (0)

static UINT D3DAPI node_count(ID3D12Device*) { return 1; }

static HRESULT D3DAPI create_queue(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
    if (!desc) {
        return E_INVALIDARG;
    }
    D3D12XBOX_COMMAND_QUEUE_DESC x{desc->Type, desc->Flags, 0, 0};
    return queue_create(&x, iid, out);
}
static HRESULT D3DAPI create_queue_x(ID3D12Device*, const D3D12XBOX_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
    return queue_create(desc, iid, out);
}
static HRESULT D3DAPI create_allocator(ID3D12Device*, D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out) {
    return allocator_create(type, iid, out);
}
static HRESULT D3DAPI create_list(ID3D12Device*, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                  ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial, REFIID iid,
                                  void** out) {
    D3D12XBOX_COMMAND_LIST_DESC desc{type, D3D12XBOX_COMMAND_LIST_FLAG_NONE, mask, 0};
    return list_create(&desc, allocator, initial, iid, out);
}
static HRESULT D3DAPI create_list_x(ID3D12Device*, const D3D12XBOX_COMMAND_LIST_DESC* desc,
                                    ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial, REFIID iid,
                                    void** out) {
    return list_create(desc, allocator, initial, iid, out);
}

static HRESULT D3DAPI create_graphics_pipeline(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid,
                                               void** out) {
    return pipeline_create_graphics(desc, iid, out);
}
static HRESULT D3DAPI create_graphics_pipeline_x(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                 UINT extended, const D3D12XBOX_EXTENDED_GRAPHICS_PIPELINE_STATE_DESC* options,
                                                 REFIID iid, void** out) {
    if (extended && !options) return E_INVALIDARG;
    for (UINT i = 0; i < extended; ++i) {
        if (options[i].Type == D3D12XBOX_EXTENDED_GRAPHICS_PIPELINE_STATE_PIXEL_SHADER_OPTIONS) {
            if (const char* why = pixel_depth_override(options[i].PixelShaderOptions))
                return pipeline_create_graphics(desc, iid, out, why);
        }
    }
    if (extended) {
        XS_FIRST(4, "TODO d3d12_xs: CreateGraphicsPipelineStateX with %u extended descriptions (ignored)", extended);
    }
    return pipeline_create_graphics(desc, iid, out);
}
static HRESULT D3DAPI create_compute_pipeline(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid,
                                              void** out) {
    return pipeline_create_compute(desc, iid, out);
}
static HRESULT D3DAPI create_compute_pipeline_x(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                UINT extended, const D3D12XBOX_EXTENDED_COMPUTE_PIPELINE_STATE_DESC*,
                                                REFIID iid, void** out) {
    if (extended) {
        XS_FIRST(4, "TODO d3d12_xs: CreateComputePipelineStateX with %u extended descriptions (ignored)", extended);
    }
    return pipeline_create_compute(desc, iid, out);
}

static HRESULT D3DAPI check_feature(ID3D12Device*, D3D12_FEATURE feature, void* data, UINT size) {
    // The feature numbers and structs are the PC's; the host answers for what it can do, which is what the
    // translated calls will run on.
    HRESULT hr = g_host.device->CheckFeatureSupport((host::D3D12_FEATURE)feature, data, size);
    XS_FIRST(24, "d3d12_xs: CheckFeatureSupport(%d, %u bytes) -> %#lx (the host's answer)", (int)feature, size, hr);
    return hr;
}

static HRESULT D3DAPI create_descriptor_heap(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid,
                                             void** out) {
    if (desc) {
        XS_FIRST(12, "d3d12_xs: CreateDescriptorHeap(type %d, %u entries, flags %#x)", (int)desc->Type,
                 desc->NumDescriptors, (unsigned)desc->Flags);
    }
    return descriptor_heap_create(desc, iid, out);
}

static UINT D3DAPI descriptor_increment(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return device->GetDescriptorSizeInOwordsFromHeapType(type) * 16;   // the header's own numbers
}

static HRESULT D3DAPI create_root_signature(ID3D12Device*, UINT, const void* blob, SIZE_T size, REFIID iid, void** out) {
    return root_signature_create(blob, size, iid, out);
}

// --- views: entry i of the title's heap is entry i of the host's -------------------------------------------------
// A write (as opposed to the source of a copy): host_slot claims the entries for the texture path. (Before the bind
// ring, its destructor made the windows over the entries stale; the ring copies at every bind and keeps no copy.)
struct Written {
    DescriptorHeap* heap;
    uint32_t entry;
    bool busy = false;   // host_slot: another writer began after the word the caller expected
};
static std::atomic<uint64_t> g_copies_split, g_copies_clamped, g_raw_from_typeless;

// ---------------------------------------------------------------------------------------------------------------
// Descriptors the title copies itself. A console descriptor is memory: the title's code copies descriptors between its
// heaps with plain stores (the header's inline CopyDescriptorsSimple, its own loops) and may build constant buffer views
// in place (inline CreateConstantBufferView). The host heap sees none of that. Found with XL_FRAME_DUMP (2026-11-30):
// every table of the start screen's 2D pass names entries the title filled by copying from a CPU-only heap, so all its
// constant buffers and textures were null on the host.
// Most views carry the host descriptor identity in a full console slot. Inline CBVs own only 16 bytes and keep
// their cache in the layer. For the full-size views, words 4..7 = {magic | heap slot, entry
// index, the entry's write count, check}, words 0..3 = {~check, 0, 0, 0}. Buffer UAVs carry
// their entire identity in words 0..3, the size of a native buffer descriptor. A copy the title makes carries the identity
// of the entry it read. When a table is bound (descriptor_sync, from xs_list.cpp), each entry of its declared span whose
// words do not name the entry itself gets the host descriptor they name (one host copy, which tags the entry as itself),
// or, when the words are a constant buffer view the title wrote in place, a host view made from them. An entry that is
// up to date costs a compare of 3 words (the shadow is cacheable memory, xs_resource.cpp heap_memory).
// Nothing is scanned per frame: only the entries of tables the title binds, and only their declared length.
// ---------------------------------------------------------------------------------------------------------------
static const uint32_t kTagMagic = 0x58440000u;   // 'XD' in the high half, the heap's slot in the low half
static std::atomic<uint64_t> g_sync_checked, g_sync_copied, g_sync_stale, g_sync_cbv_inline, g_sync_unknown,
    g_sync_unbounded, g_sync_cut, g_sync_gone, g_sync_binds, g_sync_ticks, g_sync_half_copies, g_copies_onto_themselves;
static std::atomic<uint32_t> g_sync_widest;
static inline uint32_t* tag_words(const DescriptorHeap* heap, uint32_t index) {
    return (uint32_t*)(heap->shadow + (size_t)index * 32);
}
void note_float_view(DescriptorHeap* heap, uint32_t index, const host::D3D12_SHADER_RESOURCE_VIEW_DESC& desc, bool backed) {
    const int channels = known_float_channels(desc.Format);
    const bool texture2d = backed && desc.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2D;
    const bool exact = texture2d && desc.Format == host::DXGI_FORMAT_R32_UINT &&
                       desc.Shader4ComponentMapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (exact) write_view_plane(heap->volume_formats, heap->count * 8, index * 8, 8, kR32UintSrv, 0);
    write_float_bits(heap, index, 1, texture2d && channels == 1, 0, channels == 0, channels == 1, 0, 0, 0, exact,
                     decoded_float_format(desc.Format));
}
// vol32: a null UAV and who made it. Title: the title called CreateUnorderedAccessView with no resource (a null
// descriptor, the GDK's contract: "Direct3D 11-like null binding behavior (reading 0s, writes are discarded)",
// ID3D12Device::CreateUnorderedAccessView). Layer: the title named a resource, but the layer wrote a null view in its
// place (no host object, a format or plane the host cannot use, a depth twin missing): the title's stores would land
// on the console and are lost here, so such a slot proves nothing.
enum class UavNull : uint8_t { None, Title, Layer };
static std::atomic<uint64_t> g_title_null_volumes, g_layer_null_volumes;   // views written (stats line, XsTestCounter)
// XL_TITLE_NULL_VOLUME=0 (control only): the title's own null Texture3D UAV gets no store proof, as before vol32 (the
// world's ~114 lighting ExecuteIndirect dispatches per frame with a null R32_UINT volume are refused by name again).
static const bool g_title_null_volume = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_TITLE_NULL_VOLUME", v, 4) == 1 && v[0] == L'0');
}();
uint64_t title_null_volumes() { return g_title_null_volumes.load(std::memory_order_relaxed); }
uint64_t layer_null_volumes() { return g_layer_null_volumes.load(std::memory_order_relaxed); }
// XL_VOLUME_UNORM8=0 (control only): no 8-bit UNORM volume proof, as before vol32 (R8G8B8A8_UNORM volumes without
// evidence are refused by name, with float evidence served as the named float-to-UNORM conversion)
static const bool g_volume_unorm8 = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_VOLUME_UNORM8", v, 4) == 1 && v[0] == L'0');
}();
// XL_VOLUME_R16F=0 (control only): R16_FLOAT volumes without the store proof, as before the nullview fix (the lighting
// chain's volume stores are refused by name again; xstest --volume-packing case 15 must fail, build.cmd)
static const bool g_volume_r16f = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_VOLUME_R16F", v, 4) == 1 && v[0] == L'0');
}();
static void note_uav_channels(const Written& slot, host::ID3D12Resource* object, const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d,
                              UavNull null = UavNull::None) {
    const int channels = known_float_channels(d.Format);
    const bool volume = object && d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE3D;
    // The title's own null Texture3D UAV: every store through it is discarded on the console (the GDK contract above)
    // and on the host (a D3D12 null descriptor: writes discarded, reads 0), whatever its format, and no shader arm can
    // tell the formats apart by what it reads (zeros) or writes (nothing). So the slot carries the store proof
    // (ExactStore) of a volume, for the class its format names (the twin arm that runs is the one the title's format
    // picks; both arms store nothing). No RGB10A2 selection and no UNORM conversion: nothing is converted.
    const bool null_volume = null == UavNull::Title && !object && d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE3D;
    if (null_volume) g_title_null_volumes.fetch_add(1, std::memory_order_relaxed);
    else if (null == UavNull::Layer && d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE3D)
        g_layer_null_volumes.fetch_add(1, std::memory_order_relaxed);
    // vol32: a backed R8G8B8A8_UNORM volume is exact through the shader's 8-bit UNORM selector (translator 114,
    // xl_unorm_8888: the console's conversion, measured on the PC Radeon, handed to the host as q / 255), as RGB10A2 is
    // through xl_unorm_1010102; a program without that selector refuses it (xs_list.cpp typed_views_ok)
    const bool unorm8 = volume && g_volume_unorm8 && d.Format == host::DXGI_FORMAT_R8G8B8A8_UNORM;
    unsigned format = static_cast<unsigned>(d.Format);
    const bool texture2d = object && d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE2D && !d.Texture2D.PlaneSlice;
    if (texture2d && d.Format == host::DXGI_FORMAT_R32G32_UINT) {
        static const bool supported = [] {
            host::D3D12_FEATURE_DATA_D3D12_OPTIONS9 opt{};
            host::D3D12_FEATURE_DATA_FORMAT_SUPPORT support{host::DXGI_FORMAT_R32G32_UINT};
            return SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_D3D12_OPTIONS9, &opt, sizeof opt)) &&
                   opt.AtomicInt64OnTypedResourceSupported &&
                   SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
                   (support.Support2 & host::D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
        }();
        if (supported) format = kPackedAtomicUav;
    } else if (texture2d && d.Format == host::DXGI_FORMAT_R32_UINT) {
        format = kR32UintUav;
    } else if (null == UavNull::Layer) {
        format = kLayerNullUav;
    } else if (format >= kLayerNullUav) {
        format = 0;
    }
    write_view_plane(slot.heap->volume_formats, slot.heap->count * 8, slot.entry * 8, 8, format, 0);
    write_float_bits(slot.heap, slot.entry, 1, 0, volume && channels == 1, channels == 0, channels == 1,
                     (volume && ((exact_volume_format(d.Format) && (g_volume_r16f || d.Format != host::DXGI_FORMAT_R16_FLOAT)) ||
                                 unorm8)) || (null_volume && g_title_null_volume),
                     volume && d.Format == host::DXGI_FORMAT_R10G10B10A2_UNORM,
                     object && unorm_store_format(d.Format), true, 0, unorm8);
}
// ---------------------------------------------------------------------------------------------------------------
// The write protocol (night4fix, the 2026-12-03 re-audits S1/S2 and AUDIT-fable-3 F1-F5). An entry's publication word
// (tag_gen: generation in bits 0..28, kind in 29..31, xs_buffer_uav.h) changes only by compare-exchange, and every writer
// of the entry's host view moves it FIRST, before the host view and before anything that describes the view (alias
// kinds, ring revisions):
//   - a writer whose view carries a proof (a buffer UAV of the title, an API copy) and every write of a bind (guest
//     copies, refusals, constant buffer views it makes, identities it copies or tags again) BEGINS (`begin_write`:
//     generation + 1, kind 2 "being written"), then, under the stripe of its entries (EntryLock), checks that no later
//     writer began (else it writes nothing: the later one writes after it), writes the host view, stores the title's
//     words and ENDS (`end_write`: generation + 1 and its kind, by compare-exchange from its begin). An end fails only
//     when another writer began meanwhile; that writer is either a stripe writer (it waits for the stripe and writes
//     after: the entry is left to it, kind 2 stays) or a writer without proof (below): the entry becomes invalid (kind 3)
//     and that writer writes its view again under the stripe.
//   - a writer whose view carries no proof (SRVs, texture UAVs: `tag_self`; the title's constant buffer views:
//     install_cbv) sets generation + 1 and kind 0 at once, stores its words, writes its view and then looks at the word
//     once more (F3): when it moved meanwhile, or its begin replaced a kind 2, a bind wrote into the entry over or
//     under it; it takes the stripe (the bind holds it to its end) and writes everything again. The title's view is
//     last. RTV, DSV and sampler heaps have no words and no binds of ours.
//   - a bind holds the entry's stripe across its whole write, begins only from the word it read again under the stripe
//     (`expect`), reads the title's bytes once more after its begin and takes the begin back when they changed (a
//     title write without proof that stored its words and looked at its word between the bind's read and its begin:
//     BindCheck; the title's writer fences its stores before that look, so one of the two always sees the other), and
//     changes the title's bytes only by a 16-byte compare-exchange from the bytes it read (F1,
//     `words_exchange`): the title's own plain stores into its descriptors (an inline CBV and the list node it keeps at
//     byte 24: the night4 world crash) are never overwritten. When the bytes changed meanwhile the write ends invalid
//     (kind 3), nothing is remembered, and the next bind resolves the title's bytes.
//   - a bind that meets kind 2 or whose begin fails waits for the stripe and reads again (F2): a bind of another thread
//     is done then; it yields only when the words changed or the entry is still being written (a title write that has
//     not reached its stripe yet), counted (`buffer_sync_busy`, "CBVs a bind left").
// So: while a write is in progress readers see kind 2 (d16 bits 0, raw aliases refused as Identity); a published kind
// 4..7 names exactly the host view in place (a memo keyed by it is void after any write); equal source words before and
// after a host copy mean the copy read that publication's view (U1; a guest copy reads its source into a scratch entry
// first and leaves the destination's view as it was when the source moved, F5). The words are stored before the end, so
// a reader that sees the end sees the words.
// XL_DESCRIPTOR_RULE_OFF=<rule>[,<rule>...] (controls of xstest --desc only): each rule of the protocol off by its name,
// so that every rule is shown to matter by a fixture of its own (build.cmd): begin_expect, write_current, end_cas,
// writing_skip, end_generation, bind_stripe, plain_redo, words_cas, scratch, fingerprint, begin_words, title_fence,
// identity_once, cbv_same (descriptions at kRuleNames).
// ---------------------------------------------------------------------------------------------------------------
enum WriteRule : uint32_t {
    kRuleBeginExpect = 1u << 0,
    kRuleWriteCurrent = 1u << 1,
    kRuleEndCas = 1u << 2,
    kRuleWritingSkip = 1u << 3,
    kRuleEndGeneration = 1u << 4,
    kRuleBindStripe = 1u << 5,
    kRulePlainRedo = 1u << 6,
    kRuleWordsCas = 1u << 7,
    kRuleScratch = 1u << 8,
    kRuleFingerprint = 1u << 9,
    kRuleBeginWords = 1u << 10,
    kRuleTitleFence = 1u << 11,
    kRuleIdentityOnce = 1u << 12,
    kRuleCbvSame = 1u << 13,
    kRuleCount = 14,
};
static const char* const kRuleNames[kRuleCount][2] = {
    {"begin_expect", "a bind's write begins only from the word it validated; it yields to any other writer"},
    {"write_current", "a writer under the stripe writes nothing when a later writer began"},
    {"end_cas", "an end is a compare-exchange from its begin (off: a plain store that always stands)"},
    {"writing_skip", "a bind does not resolve an entry that is being written (kind 2)"},
    {"end_generation", "S2: the end of a title's buffer UAV write takes the generation after its begin"},
    {"bind_stripe", "F2: a bind that meets kind 2 or a failed begin waits for the stripe and reads again"},
    {"plain_redo", "F3: a writer without proof looks at its word after its view and writes again under the stripe"},
    {"words_cas", "F1: a bind changes the title's bytes only by compare-exchange from the bytes it read"},
    {"scratch", "F5: a guest copy reads its source into a scratch entry; a moved source leaves the destination's view"},
    {"fingerprint", "NIT: an older publication of an entry itself is tagged again only over the same view"},
    {"begin_words", "F3: a bind reads the title's bytes again after its begin and takes the begin back when they changed"},
    {"title_fence", "F3: a writer without proof fences its stores before it looks at its word again"},
    {"identity_once", "S1 of AUDIT-fable-4: a bind's identity copy that fails without yielding to a writer is made once and "
                      "counted by name (off: retried kBindRounds rounds and counted as left to a writer)"},
    {"cbv_same", "aliasfix: a bind does not write a constant buffer view again when the view it resolves is the one in "
                 "place (off: written again with its ring revisions at every miss of the direct-mapped cache)"},
};
static uint32_t rules_off() {
    static const uint32_t off = [] {
        char v[256];
        const DWORD n = GetEnvironmentVariableA("XL_DESCRIPTOR_RULE_OFF", v, sizeof v);
        if (!n || n >= sizeof v) return 0u;
        uint32_t mask = 0;
        for (char* at = v; *at;) {
            char* end = at;
            while (*end && *end != ',') ++end;
            const char keep = *end;
            *end = 0;
            for (uint32_t r = 0; r < kRuleCount; ++r) {
                if (!strcmp(at, kRuleNames[r][0])) {
                    mask |= 1u << r;
                    xl::log("d3d12_xs: XL_DESCRIPTOR_RULE_OFF (control only): the write protocol's rule %s is off (%s)",
                            kRuleNames[r][0], kRuleNames[r][1]);
                }
            }
            at = keep ? end + 1 : end;
        }
        return mask;
    }();
    return off;
}
static inline bool rule_off(uint32_t rule) { return (rules_off() & rule) != 0; }
static inline uint32_t publication_now(const DescriptorHeap* heap, uint32_t index) {
    return *reinterpret_cast<const volatile uint32_t*>(&heap->tag_gen[index]);
}
uint32_t descriptor_publication(const DescriptorHeap* heap, uint32_t index) {
    return heap->tag_gen && index < heap->count ? publication_now(heap, index) : 0;
}
static inline uint32_t publication_kind(uint32_t publication) { return publication >> 29; }
static inline uint32_t publication_cas(DescriptorHeap* heap, uint32_t index, uint32_t expected, uint32_t value) {
    return (uint32_t)InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&heap->tag_gen[index]), (LONG)value,
                                                (LONG)expected);
}
// Generations stop at 2^29 - 1 (xs_buffer_uav.h): from then on an entry's copies cannot be told from older ones, and a
// buffer UAV publication with that generation is never accepted. Logged once, counted (descriptor_tags_log).
static std::atomic<uint64_t> g_generation_saturated;
static uint32_t next_generation(uint32_t publication) {
    const uint32_t next = next_descriptor_generation(publication);
    if ((next & kTagGenerationMask) == kTagGenerationMask &&
        g_generation_saturated.fetch_add(1, std::memory_order_relaxed) == 0)
        xl::log("d3d12_xs: a descriptor entry was written 2^29 - 1 times: its write count stays there, copies of it are "
                "no longer told from older ones (its buffer UAV publications are refused); logged once, counted at exit");
    return next;
}
static inline uint32_t invalid_after(uint32_t publication) {
    return (next_generation(publication) & kTagGenerationMask) | (kInvalidBufferTagKind << 29);
}
// Ends that did not stand (another writer began meanwhile), writes that found a later writer under the stripe.
static std::atomic<uint64_t> g_write_conflicts, g_write_skipped;
// The title's bytes a bind read under the stripe (F3, rule begin_words): its begin reads them again after its
// compare-exchange and takes the begin back when they changed. A title writer without proof stores its words, fences,
// and looks at its word (plain_write); so either the title sees the bind's begin (and writes again under the stripe) or
// the bind sees the title's words (and writes nothing). Set for the begins of one bind write (BindCheck), on its thread.
struct BindWords {
    const uint32_t* words = nullptr;
    uint32_t bytes = 0;
};
static thread_local BindWords t_bind_words;
struct BindCheck {
    BindWords before;   // (nested: a bind's write that resolves a source first)
    BindCheck(const uint32_t* words, uint32_t bytes) : before(t_bind_words) { t_bind_words = {words, bytes}; }
    ~BindCheck() { t_bind_words = before; }
};
static std::atomic<uint64_t> g_begin_taken_back;   // bind begins taken back: the title stored meanwhile
// XL_TEST_BIND_READ_STALL_US=n (tests only, the begin_words control of xstest --desc gap): a bind's begin waits n us
// after it read the entry under the stripe, so that a whole title write without proof falls between.
static uint32_t bind_read_stall_us() {
    static const uint32_t us = [] {
        wchar_t v[16];
        return GetEnvironmentVariableW(L"XL_TEST_BIND_READ_STALL_US", v, 16) ? (uint32_t)wcstoul(v, nullptr, 10) : 0u;
    }();
    return us;
}
static inline bool bind_words_moved(const DescriptorHeap* heap, uint32_t index) {
    const BindWords& b = t_bind_words;
    if (!b.words || rule_off(kRuleBeginWords)) return false;
    const __m128i* at = reinterpret_cast<const __m128i*>(tag_words(heap, index));
    const __m128i seen = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b.words));
    bool same = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(at), seen)) == 0xFFFF;
    if (same && b.bytes == 32)
        same = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(at + 1),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(b.words + 4)))) == 0xFFFF;
    return !same;
}
// The begin of a write. `expect`: ~0u for the title's writes (whatever the word is); else the word a bind validated
// under the stripe: its own write yields to any other, and is taken back when the title's bytes changed since (BindCheck).
// Returns the word set (kind `kind`), 0 when `expect` did not hold; `replaced`: the word it replaced.
static uint32_t begin_write(DescriptorHeap* heap, uint32_t index, uint32_t expect = ~0u, uint32_t kind = kWritingTagKind,
                            uint32_t* replaced = nullptr) {
    if (expect != ~0u && bind_read_stall_us()) {
        const uint64_t until = __rdtsc() + uint64_t(bind_read_stall_us()) * 3000;
        while (__rdtsc() < until) YieldProcessor();
    }
    uint32_t cur = publication_now(heap, index);
    for (;;) {
        // (a bind's write never begins over another writer's, nor over a write in progress)
        if (expect != ~0u && !rule_off(kRuleBeginExpect) && (cur != expect || publication_kind(cur) == kWritingTagKind))
            return 0;
        const uint32_t begun = (next_generation(cur) & kTagGenerationMask) | (kind << 29);
        const uint32_t seen = publication_cas(heap, index, cur, begun);
        if (seen == cur) {
            // (the compare-exchange is a full fence: the bytes read here are at least as new as the title's last look)
            if (expect != ~0u && bind_words_moved(heap, index)) {
                publication_cas(heap, index, begun, cur);   // (nothing written yet: the word as it was; else a later writer's)
                g_begin_taken_back.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            if (replaced) *replaced = cur;
            return begun;
        }
        cur = seen;
    }
}
// Under the entry's stripe, before the host view: no writer began after this one (else it writes nothing).
static inline bool write_current(const DescriptorHeap* heap, uint32_t index, uint32_t begun) {
    if (publication_now(heap, index) == begun || rule_off(kRuleWriteCurrent)) return true;
    g_write_skipped.fetch_add(1, std::memory_order_relaxed);
    return false;
}
// The end of a write begun with `begun` (its words stored already): true when `final` stands.
static bool end_write(DescriptorHeap* heap, uint32_t index, uint32_t begun, uint32_t final) {
    if (rule_off(kRuleEndCas)) {
        *reinterpret_cast<volatile uint32_t*>(&heap->tag_gen[index]) = final;
        return true;
    }
    uint32_t cur = publication_cas(heap, index, begun, final);
    if (cur == begun) return true;
    g_write_conflicts.fetch_add(1, std::memory_order_relaxed);
    // A later stripe writer (kind 2) writes after this one: left to it. Else a writer without proof began meanwhile: it
    // writes its view again under the stripe (F3); until then no proof is taken from the entry.
    while (publication_kind(cur) != kWritingTagKind) {
        const uint32_t seen = publication_cas(heap, index, cur, invalid_after(cur));
        if (seen == cur) break;
        cur = seen;
    }
    return false;
}
// F1: a bind's stores into the title's bytes of an entry (entries are 32-byte aligned in the title's heap): 16 bytes by
// one compare-exchange from the bytes the bind read (`seen`); the 32-byte form (a texture view's identity) changes bytes
// 16..31 first and puts them back when bytes 0..15 changed meanwhile. False: the title stored into the entry since the
// bind read it; nothing of the layer's is left in its bytes (counted by site). Rule words_cas off: plain stores.
enum WordsSite : uint8_t {
    kWordsGuest, kWordsRefusal, kWordsSelf, kWordsCopy, kWordsCbv, kWordsRetag, kWordsFingerprint, kWordsSites
};
static const char* const kWordsSiteNames[kWordsSites] = {
    "guest copy", "refusal", "older publication of an entry itself", "copied identity", "constant buffer view a bind made",
    "older identity tagged again", "fingerprint after a title write"};
static std::atomic<uint64_t> g_words_lost[kWordsSites];
static inline bool cas16(uint32_t* at, const uint32_t* seen, const uint32_t* want) {
    alignas(16) __int64 compare[2];
    memcpy(compare, seen, 16);
    __int64 low, high;
    memcpy(&low, want, 8);
    memcpy(&high, want + 2, 8);
    return _InterlockedCompareExchange128(reinterpret_cast<volatile __int64*>(at), high, low, compare) != 0;
}
static bool words_exchange(uint32_t* at, const uint32_t* seen, const uint32_t* want, uint32_t bytes, WordsSite site) {
    if (rule_off(kRuleWordsCas)) {
        memcpy(at, want, bytes);
        return true;
    }
    if (bytes == 32) {
        if (cas16(at + 4, seen + 4, want + 4)) {
            if (cas16(at, seen, want)) return true;
            cas16(at + 4, want + 4, seen + 4);   // (the title's bytes 0..15 are newer: bytes 16..31 as they were)
        }
    } else if (cas16(at, seen, want)) {
        return true;
    }
    g_words_lost[site].fetch_add(1, std::memory_order_relaxed);
    return false;
}
// Tests (xstest --desc): the title's buffer UAV writes wait `begin` us after their begin and `end` us between their host
// view and their end (0: not at all; one relaxed load each when not set).
static std::atomic<uint32_t> g_test_begin_stall_us, g_test_end_stall_us;
extern "C" void XsTestWriteStall(uint32_t begin_us, uint32_t end_us) {
    g_test_begin_stall_us.store(begin_us, std::memory_order_relaxed);
    g_test_end_stall_us.store(end_us, std::memory_order_relaxed);
}
static void test_stall(const std::atomic<uint32_t>& us) {
    if (const uint32_t n = us.load(std::memory_order_relaxed)) {
        const uint64_t until = __rdtsc() + uint64_t(n) * 3000;
        while (__rdtsc() < until) YieldProcessor();
    }
}

// Guest copies already resolved (cost item of the 2026-12-03 audit). The title stores the same source words into a
// destination entry every frame; resolving them each time cost a shared registry lock, a host copy, the windows' fan-out,
// an alias copy and a ring revision. Per entry, the buffer UAV words it was last resolved from are kept here (not in the
// title's slot: bytes after a 16-byte native descriptor may belong to someone else, xs_cbv_words.h), keyed by the
// destination's own publication at the resolution: words 0..2 as they are, word 3 mixed with a bijective non-linear
// function of the publication (night4fix S2: an XOR of the publication was linear, and a publication one higher could
// meet a check one higher). Every write of an entry moves its publication, so a kept memo is void the moment the
// destination is written by anything. A memo keyed by a proof (kinds 4..7) is a resolution: while the words equal it,
// the destination's host view IS that publication's (a copy made then, nothing wrote it since), and a bind does nothing.
// One keyed by kind 3 is a refusal (night4fix NIT): the reasons are permanent for the same words and an unchanged
// destination (a publication named is never current again; generations only grow), so a bind does nothing either.
// Pages of 256 entries, made only where a guest copy was resolved (16 bytes an entry), freed with the heap. Each memo is
// one aligned 16-byte store and load (MOVDQA: a single access on processors with AVX, as this PC's; the four words of a
// memo are never seen half old, half new). XL_DESCRIPTOR_MEMO=0: no memo (cost A/B, control of xstest --desc memo);
// XL_TEST_MEMO_IGNORE_OWN=1 (control only): memos not keyed by the destination's publication.
struct alignas(16) BufferMemo { uint32_t words[4]; };
struct BufferMemoPage { BufferMemo m[256]; };
struct BufferMemoDir {
    uint32_t pages;
    std::atomic<BufferMemoPage*> page[1];
};
static std::atomic<uint64_t> g_memo_pages;
static bool memo_on() {
    static const bool on = [] {
        wchar_t v[4];
        const bool off = GetEnvironmentVariableW(L"XL_DESCRIPTOR_MEMO", v, 4) && v[0] == L'0';
        if (off) xl::log("d3d12_xs: XL_DESCRIPTOR_MEMO=0: guest copies are resolved at every bind (no memo)");
        return !off;
    }();
    return on;
}
static bool memo_ignores_own() {
    static const bool on = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_MEMO_IGNORE_OWN", v, 4) && v[0] == L'1';
    }();
    return on;
}
static BufferMemoPage* memo_page(DescriptorHeap* heap, uint32_t index) {
    BufferMemoDir* dir = heap->buffer_memo.load(std::memory_order_acquire);
    if (!dir) {
        const uint32_t pages = (heap->count + 255) / 256;
        const size_t bytes = sizeof(BufferMemoDir) + sizeof(std::atomic<BufferMemoPage*>) * (pages ? pages - 1 : 0);
        auto* fresh = static_cast<BufferMemoDir*>(calloc(1, bytes));
        if (!fresh) return nullptr;
        fresh->pages = pages;
        BufferMemoDir* expected = nullptr;
        if (heap->buffer_memo.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
            dir = fresh;
            mem::rows[mem::R_TABLES].grow((int64_t)bytes);
        } else {
            free(fresh);
            dir = expected;
        }
    }
    auto& slot = dir->page[index / 256];
    BufferMemoPage* page = slot.load(std::memory_order_acquire);
    if (page) return page;
    auto* fresh = new (std::nothrow) BufferMemoPage();
    if (!fresh) return nullptr;
    if (slot.compare_exchange_strong(page, fresh, std::memory_order_acq_rel)) {
        g_memo_pages.fetch_add(1, std::memory_order_relaxed);
        mem::rows[mem::R_TABLES].grow((int64_t)sizeof(BufferMemoPage));
        return fresh;
    }
    delete fresh;
    return page;
}
void buffer_memo_forget(DescriptorHeap* heap) {
    BufferMemoDir* dir = heap->buffer_memo.exchange(nullptr, std::memory_order_acq_rel);
    if (!dir) return;
    for (uint32_t i = 0; i < dir->pages; ++i) {
        if (BufferMemoPage* page = dir->page[i].load(std::memory_order_relaxed)) {
            delete page;
            g_memo_pages.fetch_sub(1, std::memory_order_relaxed);
            mem::rows[mem::R_TABLES].grow(-(int64_t)sizeof(BufferMemoPage));
        }
    }
    mem::rows[mem::R_TABLES].grow(
        -(int64_t)(sizeof(BufferMemoDir) + sizeof(std::atomic<BufferMemoPage*>) * (dir->pages ? dir->pages - 1 : 0)));
    free(dir);
}
// murmur3's finaliser: a bijection of 32 bits, so two publications never mix to the same word.
static inline uint32_t memo_mix(uint32_t own) {
    if (memo_ignores_own()) return 0x6D656D6Fu;
    own ^= own >> 16;
    own *= 0x85EBCA6Bu;
    own ^= own >> 13;
    own *= 0xC2B2AE35u;
    return own ^ (own >> 16);
}
// True when entry `index` (publication `own`) was resolved (or refused) from exactly `words` and was not written since.
static bool memo_matches(const DescriptorHeap* heap, uint32_t index, const uint32_t* words, uint32_t own) {
    if (!memo_on() || (own & kTagGenerationMask) == kTagGenerationMask || publication_kind(own) == 1 ||
        publication_kind(own) == kWritingTagKind)
        return false;
    const BufferMemoDir* dir = heap->buffer_memo.load(std::memory_order_acquire);
    const BufferMemoPage* page = dir ? dir->page[index / 256].load(std::memory_order_acquire) : nullptr;
    if (!page) return false;
    alignas(16) uint32_t memo[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(memo), _mm_load_si128(reinterpret_cast<const __m128i*>(&page->m[index % 256])));
    return memo[0] == words[0] && memo[1] == words[1] && memo[2] == words[2] && memo[3] == (words[3] ^ memo_mix(own));
}
static inline bool memo_holds(const DescriptorHeap* heap, uint32_t index, const uint32_t* words, uint32_t own) {
    return publication_kind(own) >= kBufferTagKind && memo_matches(heap, index, words, own);
}
static void memo_record(DescriptorHeap* heap, uint32_t index, const uint32_t* words, uint32_t own) {
    if (!memo_on()) return;
    BufferMemoPage* page = memo_page(heap, index);
    if (!page) return;
    alignas(16) const uint32_t memo[4] = {words[0], words[1], words[2], words[3] ^ memo_mix(own)};
    _mm_store_si128(reinterpret_cast<__m128i*>(&page->m[index % 256]), _mm_load_si128(reinterpret_cast<const __m128i*>(memo)));
}

// The title's 16 bytes of a buffer UAV entry, read once (one aligned 16-byte load: never half old, half new; night4fix
// NIT: d16_execute_check read them twice and a store of the title's in between could drop a whole list).
static inline void words_now(const DescriptorHeap* heap, uint32_t index, uint32_t* out) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_loadu_si128(reinterpret_cast<const __m128i*>(tag_words(heap, index))));
}
static inline uint32_t entry_mask(const DescriptorHeap* heap) { return tag_entry_mask(heap->count); }
// The title's words of a buffer UAV entry name the host view the entry holds: its own current publication, or (a guest
// copy stored again after it was resolved) the publication its memo says it holds.
static bool buffer_uav_holds(const DescriptorHeap* heap, uint32_t index, const uint32_t* words, uint32_t publication) {
    return buffer_uav_current(words, heap->slot, index, publication, heap->tag_incarnation, entry_mask(heap)) ||
           (buffer_uav_tag(words) && memo_holds(heap, index, words, publication));
}

// ---- eitaint: the title memory a buffer UAV entry names (xs_list.cpp, "ExecuteIndirect records of left-out producers")
// When a dispatch or draw is left out, the buffer UAVs its program writes are not written; an ExecuteIndirect that reads
// its arguments from those bytes would read what the console's producer never wrote (eiroot: b7d3fdc27846c8ae read an
// uninitialised record, the async queue starved). To tell which bytes, each entry that holds a buffer UAV keeps the
// title range of its view: [at, at + bytes), keyed by the entry's publication when it was made (its own write, or the
// API or bind copy that carried it, carry_view_tags). Every write of an entry moves its publication (the write protocol),
// so a kept range is void the moment anything else writes the entry, without a store of ours; a reader takes it only
// while the publication is still that one AND the title's words still name it (buffer_uav_holds). Anything else is
// "unknown" for the reader. Pages of 256 entries (16 bytes each), made on the first buffer UAV of the page, freed with
// the heap; one aligned 16-byte store and load (as the memos). XL_EI_TAINT=0: none kept.
struct alignas(16) UavRange { uint64_t at; uint32_t bytes, publication; };
struct UavRangePage { UavRange r[256]; };
struct UavRangeDir {
    uint32_t pages;
    std::atomic<UavRangePage*> page[1];
};
static std::atomic<uint64_t> g_uav_range_pages, g_uav_ranges_noted, g_uav_ranges_carried;
static UavRangePage* uav_range_page(DescriptorHeap* heap, uint32_t index, bool create) {
    UavRangeDir* dir = heap->uav_ranges.load(std::memory_order_acquire);
    if (!dir) {
        if (!create) return nullptr;
        const uint32_t pages = (heap->count + 255) / 256;
        const size_t bytes = sizeof(UavRangeDir) + sizeof(std::atomic<UavRangePage*>) * (pages ? pages - 1 : 0);
        auto* fresh = static_cast<UavRangeDir*>(calloc(1, bytes));
        if (!fresh) return nullptr;
        fresh->pages = pages;
        UavRangeDir* expected = nullptr;
        if (heap->uav_ranges.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
            dir = fresh;
            mem::rows[mem::R_TABLES].grow((int64_t)bytes);
        } else {
            free(fresh);
            dir = expected;
        }
    }
    auto& slot = dir->page[index / 256];
    UavRangePage* page = slot.load(std::memory_order_acquire);
    if (page || !create) return page;
    auto* fresh = new (std::nothrow) UavRangePage();
    if (!fresh) return nullptr;
    if (slot.compare_exchange_strong(page, fresh, std::memory_order_acq_rel)) {
        g_uav_range_pages.fetch_add(1, std::memory_order_relaxed);
        mem::rows[mem::R_TABLES].grow((int64_t)sizeof(UavRangePage));
        return fresh;
    }
    delete fresh;
    return page;
}
static void uav_range_store(DescriptorHeap* heap, uint32_t index, uint64_t at, uint32_t bytes, uint32_t publication) {
    UavRangePage* page = uav_range_page(heap, index, true);
    if (!page) return;
    alignas(16) const UavRange r{at, bytes, publication};
    _mm_store_si128(reinterpret_cast<__m128i*>(&page->r[index % 256]), _mm_load_si128(reinterpret_cast<const __m128i*>(&r)));
}
void uav_ranges_forget(DescriptorHeap* heap) {
    UavRangeDir* dir = heap->uav_ranges.exchange(nullptr, std::memory_order_acq_rel);
    if (!dir) return;
    for (uint32_t i = 0; i < dir->pages; ++i) {
        if (UavRangePage* page = dir->page[i].load(std::memory_order_relaxed)) {
            delete page;
            g_uav_range_pages.fetch_sub(1, std::memory_order_relaxed);
            mem::rows[mem::R_TABLES].grow(-(int64_t)sizeof(UavRangePage));
        }
    }
    mem::rows[mem::R_TABLES].grow(
        -(int64_t)(sizeof(UavRangeDir) + sizeof(std::atomic<UavRangePage*>) * (dir->pages ? dir->pages - 1 : 0)));
    free(dir);
}
// The title range of the buffer UAV entry `index` holds now: true with [*at, *at + *bytes), false when not known (no
// buffer UAV with a proof, a range kept for an older publication, words that no longer name it, a saturated generation).
bool uav_range_at(const DescriptorHeap* heap, uint32_t index, uint64_t* at, uint32_t* bytes) {
    if (!heap || !heap->tag_gen || index >= heap->count) return false;
    const UavRangeDir* dir = heap->uav_ranges.load(std::memory_order_acquire);
    const UavRangePage* page = dir ? dir->page[index / 256].load(std::memory_order_acquire) : nullptr;
    if (!page) return false;
    const uint32_t publication = publication_now(heap, index);
    if (publication_kind(publication) < kBufferTagKind || (publication & kTagGenerationMask) == kTagGenerationMask) return false;
    alignas(16) UavRange r;
    _mm_store_si128(reinterpret_cast<__m128i*>(&r), _mm_load_si128(reinterpret_cast<const __m128i*>(&page->r[index % 256])));
    if (r.publication != publication || !r.bytes) return false;
    uint32_t words[4];
    words_now(heap, index, words);
    if (!buffer_uav_holds(heap, index, words, publication)) return false;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (publication_now(heap, index) != publication) return false;   // (written meanwhile)
    *at = r.at;
    *bytes = r.bytes;
    return true;
}
// A copy of a buffer UAV (carry_view_tags): the source's range, if it holds one for the publication read before the
// copy (`publication`), goes with it, keyed by the destination's new publication `final`.
static void uav_range_carry(const DescriptorHeap* source, uint32_t src, uint32_t publication, DescriptorHeap* dest,
                            uint32_t dst, uint32_t final) {
    if (!ei_taint_mode() || !source || !source->tag_gen || src >= source->count) return;
    const UavRangeDir* dir = source->uav_ranges.load(std::memory_order_acquire);
    const UavRangePage* page = dir ? dir->page[src / 256].load(std::memory_order_acquire) : nullptr;
    if (!page) return;
    alignas(16) UavRange r;
    _mm_store_si128(reinterpret_cast<__m128i*>(&r), _mm_load_si128(reinterpret_cast<const __m128i*>(&page->r[src % 256])));
    if (r.publication != publication || !r.bytes) return;
    uav_range_store(dest, dst, r.at, r.bytes, final);
    g_uav_ranges_carried.fetch_add(1, std::memory_order_relaxed);
}
void uav_ranges_log() {
    xl::log("d3d12_xs eitaint buffer UAV title ranges: noted %llu, carried by copies %llu, pages live %llu (%llu KiB)",
            g_uav_ranges_noted.load(), g_uav_ranges_carried.load(), g_uav_range_pages.load(),
            g_uav_range_pages.load() * sizeof(UavRangePage) / 1024);
}
uint32_t descriptor_d16_uint_bits(const DescriptorHeap* heap, uint32_t index) {
    if (!heap || !heap->tag_gen || index >= heap->count) return 0;
    const uint32_t publication = publication_now(heap, index);
    if (publication_kind(publication) < kBufferTagKind) return 0;
    uint32_t words[4];
    words_now(heap, index, words);
    return buffer_uav_holds(heap, index, words, publication) ? buffer_uav_uint_bits(publication) : 0;
}
// True when no proof may be taken from the entry (raw aliases refuse it as Identity, copies carry kind 3): it is being
// written, tagged invalid, or its 16-byte words name a view it does not hold. A buffer SRV's own 16-byte words with its
// kind-0 publication (and a guest copy of one resolved, AUDIT-fable-3 NIT) are not invalid: kind 0 carries no proof,
// but its copies are copies of a view (before, they read back as invalid and every API copy of a buffer SRV became kind 3).
bool descriptor_buffer_uav_invalid(const DescriptorHeap* heap, uint32_t index) {
    if (!heap->tag_gen) return false;
    const uint32_t publication = publication_now(heap, index);
    if (publication_kind(publication) == kWritingTagKind) return true;   // being written (S1)
    uint32_t words[4];
    words_now(heap, index, words);
    if (!buffer_uav_publication(publication) && !buffer_uav_tag(words)) return false;
    if (publication_kind(publication) == 0)
        return !buffer_words_name(words, heap->slot, index, publication, heap->tag_incarnation, entry_mask(heap)) &&
               !memo_matches(heap, index, words, publication);
    return publication_kind(publication) == kInvalidBufferTagKind || !buffer_uav_holds(heap, index, words, publication);
}
// A fingerprint of the host view an entry holds now (11 bits, never 0; 0: none, for entries outside the host heap and
// heaps of more than 2^21 entries): folded into word 1 of the entry's identity, so that words stored back by the title
// can be told to name the same view (AUDIT-fable-3 NIT: "the same view, made again" was assumed).
static uint32_t view_fingerprint(const DescriptorHeap* heap, uint32_t index) {
    if (heap->count > (1u << kTagEntryBits) || index >= (heap->mirror ? heap->mirror_count : heap->host_count)) return 0;
    const uint8_t* at = (const uint8_t*)((heap->mirror ? heap->mirror_cpu : heap->host_cpu) + (SIZE_T)index * heap->host_increment);
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (uint32_t k = 0, n = heap->host_increment < 64 ? heap->host_increment : 64; k + 8 <= n; k += 8) {
        uint64_t v;
        memcpy(&v, at + k, 8);
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    const uint32_t fp = uint32_t(h ^ (h >> 22) ^ (h >> 44)) & ((1u << (32 - kTagEntryBits)) - 1);
    return fp ? fp : 1;
}
static inline uint32_t word1_of(const DescriptorHeap* heap, uint32_t entry, uint32_t fingerprint) {
    return heap->count > (1u << kTagEntryBits) ? entry : entry | (fingerprint << kTagEntryBits);
}
static inline uint32_t fingerprint_of(const DescriptorHeap* heap, uint32_t word1) {
    return heap->count > (1u << kTagEntryBits) ? 0 : word1 >> kTagEntryBits;
}
// The 16-byte identity of an entry: the buffer UAV words naming the entry itself with `publication` (any kind) and the
// fingerprint of the view it holds.
static void buffer_words(const DescriptorHeap* heap, uint32_t entry, uint32_t publication, uint32_t fingerprint,
                         uint32_t* out) {
    const uint32_t magic = kBufferTag | heap->slot, w1 = word1_of(heap, entry, fingerprint);
    out[0] = magic;
    out[1] = w1;
    out[2] = publication;
    out[3] = buffer_uav_check(magic, w1, publication, heap->tag_incarnation);
}
// Stores of a writer's own write (the title's call, or a copy the title asked for): the console writes these bytes too.
static void buffer_uav_words(DescriptorHeap* heap, uint32_t entry, uint32_t publication, uint32_t fingerprint) {
    alignas(16) uint32_t words[4];
    buffer_words(heap, entry, publication, fingerprint, words);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tag_words(heap, entry)), _mm_load_si128(reinterpret_cast<const __m128i*>(words)));
}
// The 32-byte identity of an entry (a texture view): words 4..7 = {magic | heap slot, word 1 as above, publication,
// check}, words 0..3 = {~check, 0, 0, 0}.
static inline uint32_t self_check(uint32_t magic, uint32_t word5, uint32_t publication) {
    return magic ^ word5 ^ publication ^ 0xA5A5A5A5u;
}
static void identity_words(const DescriptorHeap* heap, uint32_t i, uint32_t publication, uint32_t fingerprint, uint32_t* w) {
    const uint32_t magic = kTagMagic | heap->slot, w5 = word1_of(heap, i, fingerprint), check = self_check(magic, w5, publication);
    w[0] = ~check;
    w[1] = w[2] = w[3] = 0;
    w[4] = magic;
    w[5] = w5;
    w[6] = publication;
    w[7] = check;
}
static void self_words(DescriptorHeap* heap, uint32_t i, uint32_t publication, uint32_t fingerprint) {
    alignas(16) uint32_t w[8];
    identity_words(heap, i, publication, fingerprint, w);
    memcpy(tag_words(heap, i), w, sizeof w);
}
// Direct tables may have been rewritten by the guest since their bind. A
// resolved native copy deliberately publishes only the first 16 bytes (the
// trailing 16 bytes belong to the title). Both forms name the same completed
// kind-0 publication; neither a buffer UAV kind nor a stale memo is evidence.
static const bool g_exact_texture_copy16 = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_EXACT_TEXTURE_COPY16", v, 4) == 1 && v[0] == L'0');
}();
bool descriptor_exact_texture_view(const DescriptorHeap* heap, uint32_t entry, uint8_t format) {
    if (!heap->tag_gen || entry >= heap->count) return false;
    const uint32_t publication = publication_now(heap, entry);
    if (publication_kind(publication) != 0 || publication == kTagGenerationMask) return false;
    if (static_cast<uint8_t>(volume_formats_at(heap, entry)) != format) return false;
    const uint32_t* at = tag_words(heap, entry);
    alignas(16) uint32_t w[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(w), _mm_loadu_si128(reinterpret_cast<const __m128i*>(at)));
    if (g_exact_texture_copy16 && buffer_uav_tag(w))
        return fingerprint_of(heap, w[1]) &&
               buffer_words_name(w, heap->slot, entry, publication, heap->tag_incarnation, entry_mask(heap)) &&
               publication_now(heap, entry) == publication;
    _mm_store_si128(reinterpret_cast<__m128i*>(w + 4), _mm_loadu_si128(reinterpret_cast<const __m128i*>(at + 4)));
    return w[4] == (kTagMagic | heap->slot) && (w[5] & entry_mask(heap)) == entry &&
           fingerprint_of(heap, w[5]) && w[6] == publication && w[7] == self_check(w[4], w[5], w[6]) &&
           w[0] == ~w[7] && !(w[1] | w[2] | w[3]) && publication_now(heap, entry) == publication;
}
// The stripes of the entries (night4fix NIT: one lock per 64 bytes, no false sharing). A stripe covers blocks of 64
// entries of a heap (a copy of a range takes few), 64 stripes. Every proof-carrying writer holds the stripes of its
// entries from its check of the publication to its end (the write protocol above). Order: the heap registry's lock
// (lock_descriptor_source) before stripes; several stripes only all at once, ascending (EntryLocks); the texture copy
// lock after. Depth twins (xs_twin.cpp): stripe -> twin g_lock (shared, lookup only: twin_find in a redo); g_make_lock
// and D3D12 creation never under a stripe (S1/N1 of AUDIT-merge-fable: a view's twins are made before its begin,
// uav_twins_first / srv_twins_first; twin_depth / twin_stencil count an ask under a stripe and do not make there).
struct alignas(64) EntryStripe { SRWLOCK lock; };
static EntryStripe g_entry_locks[64];
// EntryLocks objects of this thread that hold stripes (xs_twin.cpp asks: nothing that allocates or creates under one).
static thread_local uint32_t t_stripes_held;
bool entry_stripe_held() { return t_stripes_held != 0; }
static inline uint32_t entry_stripe(const DescriptorHeap* heap, uint32_t block) {
    return ((block * 0x9E3779B1u) ^ (uint32_t(heap->slot) * 0x85EBCA6Bu)) >> 26;
}
struct EntryLocks {
    uint64_t want = 0, held = 0;
    void add(const DescriptorHeap* heap, uint32_t index, uint32_t count) {
        if (!count) return;
        for (uint32_t b = index >> 6, e = (index + count - 1) >> 6; b <= e && ~want; ++b) want |= 1ull << entry_stripe(heap, b);
    }
    void lock() {
        const bool had = held != 0;
        for (uint64_t m = want & ~held; m; m &= m - 1) AcquireSRWLockExclusive(&g_entry_locks[_tzcnt_u64(m)].lock);
        held |= want;
        if (!had && held) t_stripes_held++;
    }
    EntryLocks() = default;
    EntryLocks(const DescriptorHeap* heap, uint32_t index, uint32_t count = 1) {
        add(heap, index, count);
        lock();
    }
    ~EntryLocks() {
        for (uint64_t m = held; m; m &= m - 1) ReleaseSRWLockExclusive(&g_entry_locks[_tzcnt_u64(m)].lock);
        if (held) t_stripes_held--;
    }
    EntryLocks(const EntryLocks&) = delete;
    EntryLocks& operator=(const EntryLocks&) = delete;
};
using EntryLock = EntryLocks;
// XL_D16_TITLE_NULL=0: the title's own null typed buffer UAV proves no d16 store (the order before chain2, 2026-12-05);
// control of xstest --d16-null only.
static bool d16_title_null_proof() {
    static const bool on = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_D16_TITLE_NULL", v, 8) && v[0] == L'0');
    }();
    return on;
}
static std::atomic<uint64_t> g_d16_title_null_views;
// title_null (chain2, 2026-12-05): the title's OWN null typed buffer UAV (no resource, no refusal of the layer). The
// console documents a null pResource as a null descriptor: reads 0, writes discarded, whatever the format and element
// count of the description (CreateUnorderedAccessView, console docs). The host view written for it is a null typed view
// of the same UINT format, and a host null descriptor discards stores the same way (gate F of nullview). So a d16 store
// through it goes nowhere on both sides: exact, whatever lanes reach it. World run r1: the clears of the lighting
// chain's light counters (17d052f416146e19, b232ff818848470a) were left out on every dispatch whose second table entry
// held such a null view (root constant "second list" 0: never stored to). Layer-made nulls still prove nothing.
static uint32_t d16_uint_bits(host::ID3D12Resource* backing, const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d,
                              bool title_null = false) {
    if (title_null && !backing && d16_title_null_proof() && d.ViewDimension == host::D3D12_UAV_DIMENSION_BUFFER &&
        !d.Buffer.StructureByteStride && !d.Buffer.Flags && !d.Buffer.CounterOffsetInBytes) {
        switch (d.Format) {
        case host::DXGI_FORMAT_R8_UINT: g_d16_title_null_views.fetch_add(1, std::memory_order_relaxed); return 8;
        case host::DXGI_FORMAT_R16G16B16A16_UINT:
        case host::DXGI_FORMAT_R16_UINT: g_d16_title_null_views.fetch_add(1, std::memory_order_relaxed); return 16;
        case host::DXGI_FORMAT_R32_UINT: g_d16_title_null_views.fetch_add(1, std::memory_order_relaxed); return 32;
        default: return 0;
        }
    }
    if (!backing || d.ViewDimension != host::D3D12_UAV_DIMENSION_BUFFER ||
        d.Buffer.StructureByteStride || d.Buffer.Flags || d.Buffer.CounterOffsetInBytes || !d.Buffer.NumElements) return 0;
    switch (d.Format) {
    case host::DXGI_FORMAT_R8_UINT: return 8;
    // The proof counts bits per channel. The translated store supplies all four
    // channels, including zero for components omitted by the GFX10 store.
    case host::DXGI_FORMAT_R16G16B16A16_UINT:
    case host::DXGI_FORMAT_R16_UINT: return 16;
    case host::DXGI_FORMAT_R32_UINT: return 32;
    default: return 0;
    }
}
// U2 of the 2026-12-03 audit: a title view with a counter has no raw alias only where the host view is TYPED (as before
// uavproof: a typed view with a counter has no raw form of the same meaning). A structured host view (its counter kept
// or dropped) gets the alias of its data span, and a raw host view (a structured view written raw because its counter
// could not be placed) is read raw as it is: translations have no counter operations (GDS is refused by the translator).
// A null view is refused as unbacked, not for its counter. XL_RAW_ALIAS_U2=0 (control of xstest --raw-outputs case 10
// only): the refusals before U2 (a dropped counter refuses, a null raw view is unbacked, only R32_UINT is aliased).
bool raw_alias_before_u2() {
    static const bool on = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_RAW_ALIAS_U2", v, 4) && v[0] == L'0';
    }();
    return on;
}
static bool counter_blocks_alias(bool counter, bool counter_kept, host::ID3D12Resource* h,
                                 const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d) {
    if (raw_alias_before_u2()) return counter && (!counter_kept || !d.Buffer.StructureByteStride);
    // (a dword view, with its counter or without, needs no alias: translator 118, gate M1; a typed view with a counter
    // has no dword form of the same meaning)
    return counter && h && !d.Buffer.StructureByteStride && !dword_view(d);
}
// The title's bytes of a CBV/SRV/UAV entry are the console's descriptor: 16 bytes for buffer views (SRVs, UAVs, CBVs),
// 32 for texture views (D3D12XBOX_DESCRIPTOR_*_SIZE_IN_BYTES). The title keeps data of its own right after a 16-byte
// view (a list node at byte 24 after an inline CBV: README "Inline CBVs own 16 bytes, not 32"; the night4 world crash
// at title+0x4e9b4b2), so the layer writes an entry's identity in the bytes the console writes there and no further:
// a 16-byte view gets the 16-byte form (the buffer UAV words with a publication of kind 0: no proof), only a texture
// view the 32-byte one. XL_TEST_SELF32=1 (control of xstest --desc bytes only): 32 bytes for every view, as before.
static bool self32_always() {
    static const bool on = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_SELF32", v, 4) && v[0] == L'1';
    }();
    return on;
}
// XL_TEST_PLAIN_STALL_US=n (tests only, xstest --desc gap): a write without proof waits n us between its begin and its
// words, as a title thread preempted there (AUDIT-fable-3 F3).
static uint32_t plain_stall_us() {
    static const uint32_t us = [] {
        wchar_t v[16];
        return GetEnvironmentVariableW(L"XL_TEST_PLAIN_STALL_US", v, 16) ? (uint32_t)wcstoul(v, nullptr, 10) : 0u;
    }();
    return us;
}
static void stall_us(uint32_t us) {
    const uint64_t until = __rdtsc() + uint64_t(us) * 3000;
    while (__rdtsc() < until) YieldProcessor();
}
// F3 of AUDIT-fable-3: a title's write without proof (count 1) is remembered on its thread, so that after its view it can
// look at its publication once more (plain_write).
struct PlainWrite {
    DescriptorHeap* heap;
    uint32_t index, begun;
    bool over_writing;   // its begin replaced a kind 2: a bind's write was in progress
    uint8_t bytes;       // the identity it stored (16 or 32; 0: none, a constant buffer view's own words)
};
static thread_local PlainWrite t_plain;
// Set while plain_write runs its body a second time under the entry's stripe (the redo). In it a view only looks up what
// its first pass made (depth twins: AUDIT-merge-fable S1/N1) and counts nothing again (N2): one title call, one count.
static thread_local bool t_redo;
// XL_TEST_TWIN_MAKE_IN_BODY=1 (tests only: the control of xstest --depth-twin redo): the twins of a view are asked for in
// the body after the begin, in a redo again under the stripe, and counted in every pass, as before S1/N1/N2.
static bool twin_make_in_body() {
    static const bool on = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_TWIN_MAKE_IN_BODY", v, 4) && v[0] == L'1';
    }();
    return on;
}
// A writer without proof: generation + 1, kind 0, the words naming the entry itself (S1: before the host view; their
// fingerprint is 0 until plain_write has the view).
static inline void tag_self(DescriptorHeap* heap, uint32_t index, uint32_t count, bool sixteen = false) {
    for (uint32_t i = index, end = index + count < heap->count ? index + count : heap->count; i < end; i++) {
        uint32_t replaced = 0;
        const uint32_t begun = begin_write(heap, i, ~0u, 0, &replaced);
        if (const uint32_t us = plain_stall_us()) stall_us(us);
        const bool form16 = sixteen && !self32_always();
        if (form16) buffer_uav_words(heap, i, begun, 0);
        else self_words(heap, i, begun, 0);
        if (count == 1) t_plain = {heap, i, begun, publication_kind(replaced) == kWritingTagKind, uint8_t(form16 ? 16 : 32)};
    }
}
// Who a ring revision is counted for (xs_ring.cpp: the last writer of each watched entry, named when a volatile raw UAV
// alias copy's proof fails at submission): the title's device calls unless a bind's write says otherwise on its thread.
static thread_local RingWriter t_ring_writer = kRingTitle;   // who the ring revisions of this thread's writes are counted for
struct RingWriterScope {
    RingWriter before;
    explicit RingWriterScope(RingWriter who) : before(t_ring_writer) { t_ring_writer = who; }
    ~RingWriterScope() { t_ring_writer = before; }
};
// How host_slot moves the publication words of the entries written (the write protocol above).
enum class Begin : uint8_t {
    Self,      // a texture view without proof, tagged as itself (tag_self, 32 bytes)
    Self16,    // a buffer view without proof (a buffer SRV), tagged as itself in its 16 bytes
    Plain,     // a view without proof whose writer stores the words (the title's install_cbv): kind 0
    Write,     // a proof-carrying write or a bind's: kind 2 until its end
    Guest,     // a bind's guest copy (as Write): the entry may keep its view (F5), so its texture slot is claimed only
               // when the copy is written
};
// Where a title handle's entry is written: for shader-visible heaps the CPU-only mirror, which every host window that
// shows the entry then copies (fan_out; README "Heap windows": one view made once, 3.6 ns per further place), for the
// others the host heap itself. `written` (null for the source of a copy): the caller writes `count` entries from here,
// after their publication words moved (`how`; `expect`: the word a bind validated, for count 1; `begun`: the words set,
// one per entry). False: nothing to write; `written->busy` when `expect` did not hold (another writer began).
static bool host_slot(D3D12_CPU_DESCRIPTOR_HANDLE handle, host::D3D12_CPU_DESCRIPTOR_HANDLE* out, Written* written,
                      uint32_t count = 1, Begin how = Begin::Self, uint32_t expect = ~0u, uint32_t* begun = nullptr) {
    if (probe::on) probe::check("host_slot (before a descriptor write)", handle.ptr, count);
    DescriptorHeap* heap = heap_of(handle.ptr);
    if (!heap) {
        XS_FIRST(8, "d3d12_xs: descriptor handle %#zx is in no heap of ours", handle.ptr);
        return false;
    }
    uint32_t index = heap_index(heap, handle.ptr);
    // The mirror has every entry of the title's heap (heaps larger than the host's included); a heap without one has its
    // host part only (anything further is counted, never written: the host writes past its heap otherwise).
    const bool beyond = index >= (heap->mirror ? heap->mirror_count : heap->host_count);
    if (written) {
        *written = {heap, index};
        if (heap->tag_gen) {
            // S1: the publication first, then the alias kinds and the ring revisions that describe the view
            if (how == Begin::Self || how == Begin::Self16) {
                // the entries' identity in the title's words (descriptors the title copies itself)
                tag_self(heap, index, count, how == Begin::Self16);
            } else {
                const bool writes = how == Begin::Write || how == Begin::Guest;
                for (uint32_t k = 0, end = index + count < heap->count ? count : heap->count - index; k < end; ++k) {
                    uint32_t replaced = 0;
                    const uint32_t b = begin_write(heap, index + k, count == 1 ? expect : ~0u,
                                                   writes ? kWritingTagKind : 0, &replaced);
                    if (!b) {
                        written->busy = true;
                        return false;
                    }
                    if (beyond && writes) end_write(heap, index + k, b, invalid_after(b));
                    else if (begun) begun[k] = b;
                    if (how == Begin::Plain && count == 1)
                        t_plain = {heap, index, b, publication_kind(replaced) == kWritingTagKind, 0};
                }
            }
        }
        if (heap->has_alias_pages()) alias_clear(heap, index, count);
        if (heap->ring) ring_changed(heap, index, count, t_ring_writer);
    }
    if (beyond) {
        g_descriptors_beyond_host.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (heap->texture_of && written && how != Begin::Guest) {
        texture_slots_claim(heap, index, count);   // the entries are written anew (a texture view sets one again after this)
    }
    if (written && (how == Begin::Self || how == Begin::Self16)) write_float_bits(heap, index, count);   // (hang4: float-view channel evidence per entry)
    if (written && heap->window_count > 1) {
        windows_written(heap, index + count - 1);   // the slot high-water (README "Heap windows", option e)
    }
    out->ptr = (heap->mirror ? heap->mirror_cpu : heap->host_cpu) + (SIZE_T)index * heap->host_increment;
    return true;
}
// Publish completed host_slot writes to their windows and invalidate copies made during the write.
static inline void fan_out(const Written& written, uint32_t count, host::D3D12_DESCRIPTOR_HEAP_TYPE type) {
    heap_fan_out(written.heap, written.entry, count, type);
    if (written.heap->ring) ring_changed(written.heap, written.entry, count, t_ring_writer);
}
// Where a copy reads an entry: the mirror for shader-visible heaps.
static bool source_slot(D3D12_CPU_DESCRIPTOR_HANDLE handle, host::D3D12_CPU_DESCRIPTOR_HANDLE* out) {
    return host_slot(handle, out, nullptr);
}
// F3 of AUDIT-fable-3: a title's write without proof (`body`: the whole device call), then one load of its publication.
// When it moved since the begin, or the begin replaced a kind 2, a bind wrote into the entry meanwhile and its view may
// lie over the title's: the call is made again under the entry's stripe (a bind holds the stripe across its write and
// begins only from a word read under it, so nothing of a bind's comes after). Its identity, stored before the view with
// no fingerprint, gets the view's fingerprint once the view is there (the title's own bytes, in its own call).
// Rule plain_redo off: no second look (the gap before F3).
static std::atomic<uint64_t> g_plain_redone;
static void plain_fingerprint(const PlainWrite& w) {
    if (!w.bytes || publication_now(w.heap, w.index) != w.begun) return;
    const uint32_t fp = view_fingerprint(w.heap, w.index);
    alignas(16) uint32_t was[8], want[8];
    // (from the words this call stored: anything the title stored into the entry since stays)
    if (w.bytes == 16) {
        buffer_words(w.heap, w.index, w.begun, 0, was);
        buffer_words(w.heap, w.index, w.begun, fp, want);
    } else {
        identity_words(w.heap, w.index, w.begun, 0, was);
        identity_words(w.heap, w.index, w.begun, fp, want);
    }
    words_exchange(tag_words(w.heap, w.index), was, want, w.bytes, kWordsFingerprint);
}
template <class F>
static void plain_write(F&& body) {
    t_plain = {};
    body();
    const PlainWrite w = t_plain;
    if (!w.heap) return;
    // (the words stored before the look at the word: a bind that began after this look sees them, BindCheck)
    if (!rule_off(kRuleTitleFence)) std::atomic_thread_fence(std::memory_order_seq_cst);
    if ((publication_now(w.heap, w.index) == w.begun && !w.over_writing) || rule_off(kRulePlainRedo)) {
        plain_fingerprint(w);
        return;
    }
    g_plain_redone.fetch_add(1, std::memory_order_relaxed);
    EntryLock lock(w.heap, w.index);
    t_plain = {};
    t_redo = true;
    body();
    t_redo = false;
    if (t_plain.heap) plain_fingerprint(t_plain);
    t_plain = {};
}

// The end of a title's buffer UAV write (under its stripe, its host view written): the generation after its begin (S2 of
// the night4fix re-audit: it kept the generation it found, and a bind that had resolved a guest copy into the entry
// being written could find its memo's publication again) and the kind of the view written. Rule end_generation off: the
// generation it finds, as before night4fix.
// `at`, `bytes`: the view's title range (eitaint, uav_range_at), kept for this publication before it is published.
static void end_buffer_uav(const Written& w, uint32_t begun, uint32_t bits, uint64_t at = 0, uint64_t bytes = 0) {
    const uint32_t final = buffer_uav_publication(
        rule_off(kRuleEndGeneration) ? publication_now(w.heap, w.entry) : next_generation(begun), bits);
    buffer_uav_words(w.heap, w.entry, final, view_fingerprint(w.heap, w.entry));
    if (at && bytes && bytes <= UINT32_MAX && ei_taint_mode()) {
        uav_range_store(w.heap, w.entry, at, uint32_t(bytes), final);
        g_uav_ranges_noted.fetch_add(1, std::memory_order_relaxed);
    }
    end_write(w.heap, w.entry, begun, final);
}

static host::ID3D12Resource* host_for_view(ID3D12Resource* resource) {
    if (!resource) {
        return nullptr;
    }
    Resource* r = static_cast<Resource*>(resource);
    if (!r->h && FAILED(resource_realize(r))) {
        return nullptr;
    }
    touch(r);
    return r->h;
}

static uint32_t buffer_format_bytes(host::DXGI_FORMAT f);
// eitaint: the title bytes a buffer view of the title's description covers (the resource's or placement's title address
// `base`; raw: 4-byte elements, structured: the stride, typed: the format's size). 0 bytes: not known.
static void title_buffer_range(uint64_t base, DXGI_FORMAT format, uint64_t first, uint32_t count, uint32_t stride, bool raw,
                               uint64_t* at, uint64_t* bytes) {
    const uint64_t element = stride ? stride : raw ? 4 : buffer_format_bytes(host_format(format));
    *at = *bytes = 0;
    if (!base || !element || !count || first > (UINT64_MAX - base) / element) return;
    *at = base + first * element;
    *bytes = uint64_t(count) * element;
}
// Buffers that are ranges of a larger host buffer (a block's, a pinned pool's) start at their offset in it. The view's
// first element moves by that offset in ELEMENTS (raw: 4 bytes, structured: the stride, typed: the format's size);
// false when the offset is not on an element or the view does not fit the host buffer (the host removes the device
// for such a view: seen 2026-11-29 on WARP with the debug layer). Called after the resource is realised.
static std::atomic<uint64_t> g_buffer_views_misfit;
// Samplers made with D3D12XBOX_SAMPLER_FLAG_DISABLE_CUBEMAP_WRAP (S# word 0 bit 28): the console clamps a cube sample
// at each face's edges by the X/Y address modes, the host's cube filtering is always seamless. Translated cube samples
// (translator 54) are exact only through samplers WITHOUT the flag; immediate samplers with it are refused by the
// translator, heap and table samplers are counted here (a cube sample through one is the only way it can differ).
static std::atomic<uint64_t> g_samplers_cube_clamp;
// Texture SRVs made with a ResourceMinLODClamp (translator 109, gathers at a level): the console's texture unit clamps
// a gather's level by it (T# MIN_LOD), the translation's Load at the level does not; counted so a run shows whether the
// title makes any (src\shader\README.md "Gathers at a level").
static std::atomic<uint64_t> g_srv_min_lod_clamp;
static bool buffer_view_place(Resource* r, host::ID3D12Resource* h, host::DXGI_FORMAT format, UINT stride, bool raw,
                              UINT64* first, UINT count) {
    const uint32_t element = raw ? 4 : stride ? stride : buffer_format_bytes(format);
    const uint64_t offset = resource_buffer_offset(r);   // (a paged region starts inside its home's buffer)
    if (!buffer_view_range(r->width, h->GetDesc().Width, offset, element, count, raw, first)) {
        g_buffer_views_misfit++;
        return false;
    }
    return true;
}

// Descriptors whose memory is title memory (design D14.2): translated when the address lies in a region (a pinned pool,
// a block, a host buffer of ours), counted when it does not. By kind: constant buffer views, raw buffer views.
static std::atomic<uint64_t> g_cbv_title, g_cbv_unbacked, g_cbv_misaligned, g_raw_buffers, g_raw_buffers_unbacked, g_raw_buffers_misaligned;
static std::atomic<uint64_t> g_cbv_past_region;   // the view goes on past the end of its (paged) region
// XL_NULL_STANDIN_POISON=1 (diagnosis, branch fans; never a default): a buffer view of title memory that no host buffer
// covers (the null stand-in: reads 0) is written over a 64 MiB upload buffer of quiet NaNs (0x7fc00000) instead, so that
// a draw or dispatch that reads one shows it (NaN positions are culled) instead of running on zeros. Counted.
static std::atomic<uint64_t> g_poison_views[2];   // [0] raw buffer SRVs, [1] constant buffer views
static host::ID3D12Resource* poison_view(uint64_t bytes, DwordView* v, int kind) {
    static const bool on = [] {
        wchar_t s[8];
        return GetEnvironmentVariableW(L"XL_NULL_STANDIN_POISON", s, 8) && s[0] == L'1';
    }();
    if (!on || !bytes) return nullptr;
    constexpr uint64_t kBytes = 64ull << 20;
    static host::ID3D12Resource* const buffer = [] {
        host::D3D12_HEAP_PROPERTIES heap{};
        heap.Type = host::D3D12_HEAP_TYPE_UPLOAD;
        host::D3D12_RESOURCE_DESC b{};
        b.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = kBytes;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        host::ID3D12Resource* r = nullptr;
        uint32_t* cpu = nullptr;
        if (FAILED(g_host.device->CreateCommittedResource(&heap, host::D3D12_HEAP_FLAG_NONE, &b,
                                                          host::D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                          IID_PPV_ARGS(&r))) ||
            FAILED(r->Map(0, nullptr, (void**)&cpu))) {
            xl::log("d3d12_xs XL_NULL_STANDIN_POISON: no poison buffer");
            return (host::ID3D12Resource*)nullptr;
        }
        for (uint64_t i = 0; i < kBytes / 4; ++i) cpu[i] = 0x7fc00000u;
        xl::log("d3d12_xs XL_NULL_STANDIN_POISON: on (diagnosis): null stand-ins of buffer views read quiet NaNs (buffer object %p)", (void*)r);
        return r;
    }();
    if (!buffer) return nullptr;
    v->first = 0;
    v->count = (UINT)((bytes > kBytes ? kBytes : (bytes + 3)) / 4);
    if (!v->count) v->count = 1;
    const uint64_t n = g_poison_views[kind].fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 1000 == 1) xl::log("d3d12_xs XL_NULL_STANDIN_POISON: %llu %s poisoned", (unsigned long long)n,
                               kind ? "constant buffer views" : "raw buffer SRVs");
    return buffer;
}
// Constant buffer views of 0 bytes over a host buffer: null views. The host's runtime removes the device
// (DXGI_ERROR_INVALID_CALL, at once, no message without its debug layer) for a buffer view of no elements; measured with
// xl-scratch\fable-audit\hostprobe case p. The title's heap holds such entries (the console's 16 bytes with a size of 0 at
// a real address; first bound when the world load starts), and descriptor_sync makes their host view at a table's bind:
// that was the heap windows' device loss of 2026-12-02 (and main's code as well). XL_CBV_EMPTY_VIEW=1: the view is made
// as before (the control of xstest --windows case 5c: the device is removed).
std::atomic<uint64_t> g_cbv_empty;
std::atomic<uint64_t> g_host_samplers;
static const bool g_cbv_empty_control = [] {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"XL_CBV_EMPTY_VIEW", v, 8) && v[0] == L'1';
}();
static std::atomic<uint64_t> g_cbv_at[16];        // constant buffer views by (address & 255) / 16
// Structured views made raw / left structured: printed under their old texts for one release; both must read 0 since
// translator 118 (every structured view is a dword view).
static std::atomic<uint64_t> g_structured_raw, g_structured_kept;

// Dword views (xs_dword_view.h; translator 118). Counters by origin (CBV, structured, raw, typeless, alias, null):
// views written, views null for "not on 4 bytes" (the first 16 addresses logged), tails (bytes % 4: floor), "4 GiB or
// more", and title component mappings that differ from the default (a raw read has no swizzle on the console: S3).
static std::atomic<uint64_t> g_dword_written[kDwordOrigins], g_dword_not4[kDwordOrigins], g_dword_tail, g_dword_huge,
    g_dword_mapping, g_dword_none[kDwordOrigins];
static const char* const kDwordOriginName[kDwordOrigins] = {"constant buffer", "structured", "raw", "typeless", "alias", "null"};
void dword_alias_written() { g_dword_written[kDwordAlias].fetch_add(1, std::memory_order_relaxed); }
// The tests' names (xs_list.cpp ring_test_counter, "dword_<name>"): written_<k>, not4_<k>, none_<k> (k: the origin's
// number, 0 constant buffer .. 5 null), tail, huge, mapping. ~0: no such counter.
uint64_t dword_test_counter(const char* name) {
    const char* const kinds[] = {"written_", "not4_", "none_"};
    const std::atomic<uint64_t>* tables[] = {g_dword_written, g_dword_not4, g_dword_none};
    for (int t = 0; t < 3; ++t) {
        const size_t n = strlen(kinds[t]);
        if (!strncmp(name, kinds[t], n) && name[n] >= '0' && name[n] < '0' + kDwordOrigins && !name[n + 1])
            return tables[t][name[n] - '0'].load();
    }
    if (!strcmp(name, "tail")) return g_dword_tail.load();
    if (!strcmp(name, "huge")) return g_dword_huge.load();
    if (!strcmp(name, "mapping")) return g_dword_mapping.load();
    return ~0ull;
}
// The span rule's verdict counted by origin (not in a redo pass: N2). True: a view to write.
static bool dword_counted(DwordSpan s, const DwordView& v, DwordOrigin origin, uint64_t title_address) {
    if (t_redo) return s == DwordSpan::Ok;
    switch (s) {
    case DwordSpan::Ok:
        g_dword_written[origin].fetch_add(1, std::memory_order_relaxed);
        if (v.tail) {
            g_dword_tail.fetch_add(1, std::memory_order_relaxed);
            XS_FIRST(8, "d3d12_xs dword view with a tail (bytes %% 4 != 0: the view covers whole dwords only): %s view at "
                        "title address %#llx, %u dwords", kDwordOriginName[origin], (unsigned long long)title_address, v.count);
        }
        return true;
    case DwordSpan::NotOn4:
        g_dword_not4[origin].fetch_add(1, std::memory_order_relaxed);
        XS_FIRST(16, "d3d12_xs: a %s view at title address %#llx is not on 4 bytes: a null view (the console masks the final "
                     "address of a raw access; no dword view expresses it)", kDwordOriginName[origin],
                 (unsigned long long)title_address);
        return false;
    case DwordSpan::Huge:
        g_dword_huge.fetch_add(1, std::memory_order_relaxed);
        XS_FIRST(8, "d3d12_xs: a %s view at title address %#llx covers 4 GiB or more: a null view", kDwordOriginName[origin],
                 (unsigned long long)title_address);
        return false;
    default:
        g_dword_none[origin].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

// A constant buffer view is written as a DWORD VIEW of the same bytes (xs_dword_view.h; src\shader\README.md section 0,
// "Buffers are read as dwords"): the translator reads constant buffers of tables and of the heap as
// StructuredBuffer<uint> elements, because the console has one buffer descriptor for every kind and the title places
// 86 % of its constant buffers on 16 or 32 bytes, which no host CBV (256) can express. A dword view takes any 4-byte
// start (raw views needed 16: 183 CBVs of world run t1 were null for that). One off 4 bytes (0x120000aec1 in t1) stays
// null by name: the console masks the FINAL address (gate M4). No copy, no per-bind work: one host view per title write,
// as for every other view; descriptor identities and the title's own copies (descriptor_sync) work unchanged.
// The host view is found before the entry is written (cbv_view): the region lookup may wait for a pinned region (up to
// 3 s), and a bind's write holds the entry's stripe. The title's own CBV (install_cbv) is a write without proof: its
// publication moves (kind 0) before the host view (S1 of the night4fix re-audit), and plain_write looks at it once more
// after the view (F3). A bind's (bind_cbv) is a bind's write: kind 2 until its end, under the stripe.
struct CbvView {
    host::D3D12_SHADER_RESOURCE_VIEW_DESC d;
    host::ID3D12Resource* h;
    uint64_t address;
    CbvWords value;   // the console's 16 bytes of the view
};
static void cbv_view(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, bool title_write, CbvView* v) {
    null_dword_srv(&v->d);   // (a null view: a dword view, as the translations declare it)
    v->h = nullptr;
    v->address = desc ? desc->BufferLocation : 0;
    v->value = {(desc ? desc->BufferLocation : 0) + D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE,
                D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT + ((uint64_t(desc ? desc->SizeInBytes : 0) + 15) >> 4)};
    if (!desc || !desc->BufferLocation) return;
    g_cbv_at[(desc->BufferLocation & 255) >> 4]++;
    // The whole view must lie in the region: a paged region ends where the title's next page is stored elsewhere, and
    // bytes past it would be another page's.
    const uint64_t want = ((uint64_t)desc->SizeInBytes + 15) & ~15ull;   // (64 bits: a size near 4 GiB must not wrap to 0)
    const Region* region = region_find(desc->BufferLocation);
    if (region && desc->BufferLocation + want > region->base + region_size(region)) {
        region = region->kind == kRegionPaged ? mem::pinned_region(desc->BufferLocation, want, true) : region;
        if (!region) {
            g_cbv_past_region++;
        }
    } else if (!region) {
        region = mem::pinned_region(desc->BufferLocation, want, true);   // a pool or a home still opening
    }
    if (!region || !region->buffer) {
        g_cbv_unbacked++;
        mem::unresolved(desc->BufferLocation, mem::U_CBV);
        XS_FIRST(8, "TODO d3d12_xs: constant buffer view at title address %#llx: no host buffer there yet", desc->BufferLocation);
        DwordView poison;
        if (host::ID3D12Resource* p = poison_view(want, &poison, 1)) dword_srv_desc(&v->d, poison), v->h = p;   // (diagnosis)
        return;
    }
    const uint64_t offset = desc->BufferLocation - region->base + (region->host_gpu - region->buffer->GetGPUVirtualAddress());
    DwordView span;
    const DwordSpan rule = want ? dword_span(offset, want, region->buffer->GetDesc().Width, false, &span) : DwordSpan::NoElements;
    if (rule == DwordSpan::NotOn4 || rule == DwordSpan::Huge) {
        if (rule == DwordSpan::NotOn4) g_cbv_misaligned++;   // (by name: M4; first 16 addresses in dword_counted)
        dword_counted(rule, span, kDwordCbv, desc->BufferLocation);
    } else if (!want && g_cbv_empty_control) {
        span.first = offset / 4;   // XL_CBV_EMPTY_VIEW=1 (control only): the view of no elements is made (device removed)
        dword_srv_desc(&v->d, span);
        v->h = region->buffer;
    } else if (!want) {
        g_cbv_empty++;   // no bytes: a null view (a host view of no elements removes the device)
        XS_FIRST(8, "d3d12_xs: constant buffer view of 0 bytes at title address %#llx (a host buffer is there): a null "
                    "view (%s; frame %llu)",
                 desc->BufferLocation, title_write ? "made by a device call" : "the title's own words, at a table's bind",
                 (unsigned long long)counters.frames.load());
    } else if (rule != DwordSpan::Ok) {
        g_cbv_past_region++;   // (past the host buffer, or 1..3 bytes: no whole dword)
        dword_counted(rule, span, kDwordCbv, desc->BufferLocation);
    } else {
        dword_counted(rule, span, kDwordCbv, desc->BufferLocation);
        dword_srv_desc(&v->d, span);
        v->h = region->buffer;
        g_cbv_title++;
    }
}
static void cbv_write_view(const CbvView& v, host::D3D12_CPU_DESCRIPTOR_HANDLE slot) {
    XS_PROBE_CALL("install_cbv: CreateShaderResourceView (dword buffer)", v.h, v.d.Format, v.d.ViewDimension, v.d.Buffer.FirstElement | (uint64_t)v.d.Buffer.NumElements << 32, g_host.device->CreateShaderResourceView(v.h, &v.d, slot));
    if (g_dred_markers) {
        dred::write(slot, v.h, &v.d, v.address);
    }
}
static void cbv_cache_put(DescriptorHeap* heap, uint32_t index, CbvWords value, uint32_t publication) {
    AcquireSRWLockExclusive(&heap->cbv_lock);
    heap->cbv_cache[index % kCbvCacheSlots] = {value, index, publication};   // (the view of `publication`)
    ReleaseSRWLockExclusive(&heap->cbv_lock);
}
static bool cbv_cached(DescriptorHeap* heap, uint32_t index, CbvWords value) {
    AcquireSRWLockShared(&heap->cbv_lock);
    const bool current = cbv_current(heap->cbv_cache[index % kCbvCacheSlots], value, index, publication_now(heap, index));
    ReleaseSRWLockShared(&heap->cbv_lock);
    return current;
}
// The title's CreateConstantBufferView (a write without proof, in plain_write).
static void install_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    CbvView v;
    cbv_view(desc, true, &v);
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    uint32_t begun = 0;
    if (!host_slot(dest, &slot, &written, 1, Begin::Plain, ~0u, &begun)) return;
    write_float_bits(written.heap, written.entry, 1);
    cbv_write_view(v, slot);
    if (written.heap->tag_gen) {
        store_cbv(tag_words(written.heap, written.entry), v.value);
        cbv_cache_put(written.heap, written.entry, v.value, begun);
    }
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}
static void D3DAPI create_cbv(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    plain_write([&] { install_cbv(desc, dest); });
}
// XL_TEST_BIND_BEGIN_STALL_US=n (tests only, xstest --desc gap): a bind's write waits n us between its begin and its host
// view, so that a title write without proof meets it (F3).
static uint32_t bind_begin_stall_us() {
    static const uint32_t us = [] {
        wchar_t v[16];
        return GetEnvironmentVariableW(L"XL_TEST_BIND_BEGIN_STALL_US", v, 16) ? (uint32_t)wcstoul(v, nullptr, 10) : 0u;
    }();
    return us;
}
// The result of a bind's write: done (written, or nothing to write), busy (its begin failed or a later writer began: a
// title write began meanwhile), lost (written, but the title's bytes changed since the bind read them: F1, kind 3).
enum class BindWrite : uint8_t { Done, Busy, Lost };
static std::atomic<uint64_t> g_cbv_busy;   // constant buffer views a bind left to a write of the title's in progress
// A constant buffer view a bind makes: bind_cbv, defined after the scratch entries (ScratchEntry) it uses.
// Rule cbv_same (branch aliasfix): a bind does not write a constant buffer view again when the write would store the
// bytes the entry holds. The cache of views made (cbv_cache) is direct mapped: 2,048 slots for a heap of 1.2 million
// entries, about 8,600 puts per world frame, so a slot lives a fraction of a frame; every later bind of a span that
// reaches the entry (the same table set again, a neighbouring table whose declared span is longer than the title filled)
// then made the same view again from the same words: a host view write, its fan-out, an alias clear and two ring
// revisions (host_slot, fan_out) for nothing. The revisions are what a volatile raw UAV alias copy's proof compares at
// submission (xs_ring.cpp, ring_check_aliases): a command list recorded before such a bind was left out whole although
// neither the title's words nor the host view had changed (shown by xstest --raw-outputs case 6c with this rule off;
// world run e3 had 760 of 793 refused lists with equal words, and ring_check_aliases names the last writer of the
// changed entry since, so that a world run says how many of them were this bind and how many the texture worker).
// The check is physical, not bookkeeping: the view the bind resolved NOW (cbv_view, as before: the address map is asked
// at every cache miss) is made in a scratch entry of the thread and its descriptor bytes are compared with the entry's
// (cbv_side_clear, bind_cbv). Equal bytes: the write would be a no-op on the mirror, so it is left out with everything that
// announces it; the write protocol runs unchanged (begin from the word read under the stripe, the title's bytes read
// again, end), so a title write without proof in flight still sees its word moved and writes again (F3). Different
// bytes (another view in place, the title's memory in another host buffer now, a null view that has its buffer now):
// the write as before, with its revisions. Soundness: between the caller's read of the word under the stripe and this
// bind's begin from that word no writer began (generations only grow: no ABA), every writer of the entry's host view
// moves the word first, and the texture worker's republish (which does not) is shut out by the slot claim before the
// compare; so the bytes compared are the bytes in place when the write is left out.
static std::atomic<uint64_t> g_cbv_same;   // constant buffer views a bind found in place: nothing written
static BindWrite bind_cbv(DescriptorHeap* heap, uint32_t index, const CbvView& v, uint32_t expect, const uint32_t* seen);

// A buffer view of a created resource whose title description is of a dword kind (structured, raw, R32_TYPELESS:
// xs_dword_view.h dword_origin) as a dword view (translator 118; before, structured_to_raw made such views raw where they
// started on 16 bytes and left the others structured, read through a raw declaration). The span rule (xs_range.h
// dword_view_range) over the title's elements, the resource's offset in its host buffer and the resource's own width;
// counted by origin. Returns the rule's verdict; on Ok the view is in *v.
static DwordSpan created_dword_view(Resource* r, host::ID3D12Resource* h, DwordOrigin origin, UINT stride, UINT64 first,
                                    UINT count, DwordView* v) {
    const uint32_t element = origin == kDwordStructured ? stride : 4;
    const DwordSpan rule = dword_view_range(r->width, h->GetDesc().Width, resource_buffer_offset(r), element, first, count,
                                            origin == kDwordStructured, v);
    if (!dword_counted(rule, *v, origin, r->address + first * element) && !t_redo) g_buffer_views_misfit++;
    return rule;
}
static RawUav dword_alias_failure(DwordSpan rule) {
    return rule == DwordSpan::NotOn4 ? RawUav::Alignment : rule == DwordSpan::NoElements ? RawUav::Unbacked : RawUav::Extent;
}

// ---------------------------------------------------------------------------------------------------------------
// Views the host takes. An invalid view description is not an error code on the host: the runtime removes the
// device (DXGI_ERROR_INVALID_CALL; the game lost its device so after ~11,000 frames, 2026-11-29: a shader resource
// view with format UNKNOWN of a texture in a console-only format the host could not make). So nothing invalid is
// given to the host: a view of a resource without a host object, in a format the host does not have, or in a format
// the host cannot use for that kind of view, becomes a null view of the same dimension (counted); the console's
// stencil and depth views of depth-stencil formats become the host's plane formats.
// ---------------------------------------------------------------------------------------------------------------
static std::atomic<uint64_t> g_null_views[4], g_plane_views;
static std::atomic<uint8_t> g_format_support[256];   // 0x80: asked; then 1 SRV, 2 typed UAV, 4 RTV, 8 DSV

static std::atomic<uint64_t> g_typed_buffer_uavs_refused;   // typed buffer UAVs in a format the host does not store typed
static bool format_usable(host::DXGI_FORMAT format, ViewKind kind) {
    if ((unsigned)format > 255) {
        return false;
    }
    uint8_t bits = g_format_support[format].load(std::memory_order_relaxed);
    if (!bits) {
        host::D3D12_FEATURE_DATA_FORMAT_SUPPORT f{};
        f.Format = format;
        bits = 0x80;
        if (SUCCEEDED(g_host.device->CheckFeatureSupport(host::D3D12_FEATURE_FORMAT_SUPPORT, &f, sizeof f))) {
            bits |= view_support(f);
        }
        g_format_support[format].store(bits, std::memory_order_relaxed);
    }
    return bits & (1u << kind);
}

static void null_view_said(ViewKind kind, const char* why, unsigned console_format, unsigned host_format_value) {
    static const char* const names[4] = {"shader resource", "unordered access", "render target", "depth stencil"};
    if (t_redo) return;   // (said and counted in the first pass of the same call: N2)
    g_null_views[kind]++;
    static std::atomic<long> said;
    if (said.fetch_add(1) < 12) {
        xl::log("d3d12_xs: a %s view (console format %u, host format %u) becomes a null view: %s", names[kind],
                console_format, host_format_value, why);
    }
}

// Depth-stencil resources: the console views their depth as R32_FLOAT / R24_UNORM_X8 and their stencil as R8_UINT
// (plane 1); the host wants its plane formats.
static host::DXGI_FORMAT plane_format(host::DXGI_FORMAT view, host::DXGI_FORMAT resource, UINT* plane) {
    const bool d32s8 = resource == host::DXGI_FORMAT_R32G8X24_TYPELESS || resource == host::DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const bool d24s8 = resource == host::DXGI_FORMAT_R24G8_TYPELESS || resource == host::DXGI_FORMAT_D24_UNORM_S8_UINT;
    if (!d32s8 && !d24s8) {
        return view;
    }
    if (view == host::DXGI_FORMAT_R8_UINT || view == host::DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
        view == host::DXGI_FORMAT_X24_TYPELESS_G8_UINT) {
        *plane = 1;
        g_plane_views++;
        return d32s8 ? host::DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : host::DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    }
    if (view == host::DXGI_FORMAT_R32_FLOAT && d32s8) {
        *plane = 0;
        g_plane_views++;
        return host::DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    }
    if ((view == host::DXGI_FORMAT_R24_UNORM_X8_TYPELESS || view == host::DXGI_FORMAT_R32_FLOAT) && d24s8) {
        *plane = 0;
        g_plane_views++;
        return host::DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }
    return view;
}

// A null view's description: the dimension kept, everything else the smallest valid (first mip, one mip, one slice).
static void null_srv_desc(host::D3D12_SHADER_RESOURCE_VIEW_DESC* d, host::D3D12_SRV_DIMENSION dimension) {
    memset(d, 0, sizeof *d);
    d->ViewDimension = dimension == host::D3D12_SRV_DIMENSION_UNKNOWN ? host::D3D12_SRV_DIMENSION_TEXTURE2D : dimension;
    d->Format = host::DXGI_FORMAT_R32_UINT;
    d->Shader4ComponentMapping = 0x1688;   // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
    if (d->ViewDimension == host::D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        d->ViewDimension = host::D3D12_SRV_DIMENSION_BUFFER;
    }
    if (d->ViewDimension != host::D3D12_SRV_DIMENSION_BUFFER) {
        UINT* w = (UINT*)&d->Texture2D;   // {most detailed mip, mips, first slice, slices} in every texture kind
        w[1] = 1;
        w[3] = 1;
        if (d->ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
            w[0] = 0;
            w[1] = 1;   // {first slice, slices}
            w[3] = 0;
        }
    }
}
static void null_uav_desc(host::D3D12_UNORDERED_ACCESS_VIEW_DESC* d, host::D3D12_UAV_DIMENSION dimension) {
    memset(d, 0, sizeof *d);
    d->ViewDimension = dimension == host::D3D12_UAV_DIMENSION_UNKNOWN ? host::D3D12_UAV_DIMENSION_TEXTURE2D : dimension;
    d->Format = host::DXGI_FORMAT_R32_UINT;
    UINT* w = (UINT*)&d->Texture2D;
    if (d->ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE1DARRAY ||
        d->ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
        w[2] = 1;   // {mip, first slice, slices}
    } else if (d->ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE3D) {
        w[2] = 1;   // {mip, first w, w size}
    } else if (d->ViewDimension == host::D3D12_UAV_DIMENSION_BUFFER) {
        d->Buffer.NumElements = 1;
    }
}
void offline_log_refused();
void raw_uav_log();
void views_log() {
    offline_log_refused();
    raw_uav_log();
    descriptor_tags_log();
    {
        char text[400];
        size_t n = 0;
        for (int k = 0; k < 16; k++) {
            n += snprintf(text + n, sizeof text - n, " %d:%llu", k * 16, g_cbv_at[k].load());
        }
        xl::log("d3d12_xs constant buffer views (written as dword views) by address %% 256:%s", text);
    }
    xl::log("d3d12_xs constant buffer views as dword views: %llu, without a host buffer %llu, not on 4 bytes %llu, past their "
            "region %llu, of 0 bytes over a host buffer (null views: the host removes the device for a view of no elements) "
            "%llu; structured buffer views made raw %llu, left structured (not on 16 bytes) %llu (both 0 since translator 118)",
            g_cbv_title.load(), g_cbv_unbacked.load(), g_cbv_misaligned.load(), g_cbv_past_region.load(), g_cbv_empty.load(),
            g_structured_raw.load(), g_structured_kept.load());
    {
        // Dword views (translator 118) by origin: written, null "not on 4 bytes", null for another rule (no elements, past
        // the host buffer or title resource; those also count in their old counters).
        char text[600];
        size_t n = 0;
        for (int k = 0; k < kDwordOrigins; k++)
            n += snprintf(text + n, sizeof text - n, "%s %s %llu", k ? ";" : "", kDwordOriginName[k], g_dword_written[k].load());
        xl::log("d3d12_xs dword views written by origin:%s", text);
        xl::log("d3d12_xs d16 proofs of the title's own null typed buffer UAVs (stores discarded on both sides): %llu",
                g_d16_title_null_views.load());
        n = 0;
        for (int k = 0; k < kDwordOrigins; k++)
            n += snprintf(text + n, sizeof text - n, "%s %s %llu/%llu", k ? ";" : "", kDwordOriginName[k], g_dword_not4[k].load(),
                          g_dword_none[k].load());
        xl::log("d3d12_xs dword views null by origin (not on 4 bytes / other rule):%s; with a tail (bytes %% 4: floor) %llu; "
                "4 GiB or more %llu; title component mappings that are not the default %llu", text, g_dword_tail.load(),
                g_dword_huge.load(), g_dword_mapping.load());
    }
    xl::log("d3d12_xs raw placed buffer views of a typeless format made raw: %llu", g_raw_from_typeless.load());
    immediate_log();
    xl::log("d3d12_xs views made null (the host could not take them): shader resource %llu, unordered access %llu, "
            "render target %llu, depth stencil %llu; depth-stencil plane views translated %llu; of the unordered access "
            "ones typed buffer views in a format the host does not store typed %llu",
            g_null_views[0].load(), g_null_views[1].load(), g_null_views[2].load(), g_null_views[3].load(),
            g_plane_views.load(), g_typed_buffer_uavs_refused.load());
    xl::log("d3d12_xs views of title memory: constant buffer views %llu translated, %llu without a host buffer (%llu "
            "of them past the end of their region), %llu not on 4 bytes; raw buffer "
            "views %llu translated, %llu without a host buffer, %llu not on an element boundary; buffer views that did not fit "
            "their host buffer %llu",
            g_cbv_title.load(), g_cbv_unbacked.load(), g_cbv_past_region.load(), g_cbv_misaligned.load(), g_raw_buffers.load(), g_raw_buffers_unbacked.load(),
            g_raw_buffers_misaligned.load(), g_buffer_views_misfit.load());
    xl::log("d3d12_xs samplers with the console's cube wrap disabled (host cube samples stay seamless): %llu",
            g_samplers_cube_clamp.load());
    xl::log("d3d12_xs texture views with a resource MinLOD clamp (a translated gather at a level ignores it): %llu",
            g_srv_min_lod_clamp.load());
    xl::log("d3d12_xs descriptor copies: split at the host part's end (the rest into the mirror only) %llu, "
            "cut at the heap's end %llu",
            g_copies_split.load(), g_copies_clamped.load());
}

// A view of a placed texture the GPU does not write (xs.h, placed_cpu_texture): the raw view of its description and
// title address (create_raw_srv), so that it is the texture path's record: uploaded at its first view, again on the
// journal's events, a GPU-written twin at the address shown instead. No host texture of the resource itself.
static void placed_cpu_srv(Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                           host::D3D12_CPU_DESCRIPTOR_HANDLE slot, const Written& place) {
    D3D12_RESOURCE_DESC rd;
    resource_desc_of(r, &rd);
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC v{};
    static_assert(offsetof(D3D12XBOX_SHADER_RESOURCE_VIEW_DESC, ResourceLocation) >= sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
    if (desc) {
        memcpy(&v, desc, sizeof *desc);   // the console's description begins with the PC's
    } else {
        // The default view: every mip, every slice, in the resource's own format.
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const bool array = rd.DepthOrArraySize > 1;
        switch (rd.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
            v.Texture1DArray.MipLevels = ~0u;
            v.Texture1DArray.ArraySize = rd.DepthOrArraySize;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            v.Texture3D.MipLevels = ~0u;
            break;
        default:
            v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Texture2DArray.MipLevels = ~0u;
            v.Texture2DArray.ArraySize = array ? rd.DepthOrArraySize : 0;
            break;
        }
    }
    if (v.Format == DXGI_FORMAT_UNKNOWN) {
        v.Format = rd.Format;
    }
    v.ResourceLocation = r->address;
    touch(r);
    texture_placed_viewed();
    XS_FIRST(32, "d3d12_xs: view of a placed CPU-filled texture at %#llx (%llu x %u x %u, format %u, view format %u) in "
                 "frame %llu: through the texture path (what is there now: %d)",
             r->address, rd.Width, rd.Height, rd.DepthOrArraySize, (unsigned)rd.Format, (unsigned)v.Format,
             (unsigned long long)counters.frames.load(),
             [&] { xl_mem_info i; return xl_mem_query((const void*)(uintptr_t)r->address, &i) ? (int)i.state : -1; }());
    DescriptorHeap* heap = heap_of(dest.ptr);
    host::D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    bool written = false;
    host::ID3D12Resource* h = texture_view(&rd, &v, &d, heap, heap ? heap_index(heap, dest.ptr) : 0, &written);
    if (written) {
        return;   // the texture path wrote the slot (and its mirror) itself, under its lock
    }
    if (!h) {
        memcpy(&d, &v, sizeof d);
        d.Format = host_format(v.Format);
        null_srv_desc(&d, d.ViewDimension);
    }
    if (heap) note_float_view(heap, heap_index(heap, dest.ptr), d, h != nullptr);
    XS_PROBE_CALL("placed_cpu_srv: CreateShaderResourceView", h, d.Format, d.ViewDimension, d.Texture2D.MostDetailedMip | (uint64_t)d.Texture2D.MipLevels << 32, g_host.device->CreateShaderResourceView(h, &d, slot));
    if (g_dred_markers) {
        dred::write(slot, h, &d);
    }
    fan_out(place, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

// A stencil view (X16_TYPELESS_G8_UINT, 120) of a D16_UNORM_S8_UINT texture: an R8_UINT view of its stencil home
// (xs_twin.cpp). The console's view returns the stencil in its second channel (G); X is no channel (0) and B, A are
// absent (0, 1), as in the host's own stencil views (X24_TYPELESS_G8_UINT). The home has the stencil in its first
// channel, so the title's component mapping is composed with "G from the first channel, R and B zero, A one".
// The home is made before the view's begin (srv_twins_first); here it is only looked up (also in a redo under the stripe).
static bool stencil_view(Resource* r, host::D3D12_SHADER_RESOURCE_VIEW_DESC* d, host::ID3D12Resource** h) {
    host::ID3D12Resource* home = twin_make_in_body() ? twin_stencil(r) : twin_find(r).stencil;
    if (!home) {
        return false;
    }
    d->Format = host::DXGI_FORMAT_R8_UINT;
    if (d->ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2D) {
        d->Texture2D.PlaneSlice = 0;
    } else {
        d->Texture2DArray.PlaneSlice = 0;
    }
    const UINT given = d->Shader4ComponentMapping;
    UINT mapping = 1u << 12;   // D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES
    for (UINT i = 0; i < 4; i++) {
        UINT source = (given >> (3 * i)) & 7;   // 0-3: the view's channel, 4: zero, 5: one
        if (source < 4) {
            source = source == 1 ? 0u : source == 3 ? 5u : 4u;
        }
        mapping |= source << (3 * i);
    }
    d->Shader4ComponentMapping = mapping;
    *h = home;
    if (!t_redo || twin_make_in_body()) twin_counters.stencil_srvs.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Twins of depth resources for views (xs_twin.cpp), AUDIT-merge-fable S1/N1: what a view needs is realised and made
// BEFORE the view's begin (host_slot), outside every entry stripe: resource_realize, the twin's heap, CreatePlacedResource2,
// a stencil home's target initialisation (up to 2 s). The body after the begin, in its first pass and in plain_write's
// redo under the stripe alike, only looks up (twin_find: the registry's shared lock); a twin it does not find gives the
// null view by name that the first pass gives (the host depth takes no unordered access). Which twin a view needs is
// decided by the same functions in both places.
enum class TwinWant : uint8_t { None, Depth, Stencil, D32Stencil };
// The description of a UAV without one on a depth resource: the depth plane in the resource's own family, mip 0, every
// slice (a host depth takes no UAV, so the default view was refused: audit NIT); false for a format without a UAV form.
static bool uav_default_desc(const Resource* r, D3D12_UNORDERED_ACCESS_VIEW_DESC* out) {
    const DXGI_FORMAT f = r->format == kD16S8 || r->format == DXGI_FORMAT_D16_UNORM ? DXGI_FORMAT_R16_UNORM
                          : r->format == DXGI_FORMAT_D32_FLOAT || is_d32s8(r)      ? DXGI_FORMAT_R32_FLOAT
                                                                                   : DXGI_FORMAT_UNKNOWN;
    if (f == DXGI_FORMAT_UNKNOWN) return false;
    *out = {};
    out->Format = f;
    out->ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    out->Texture2DArray.ArraySize = r->depth_or_array;
    return true;
}
// Which twin a texture UAV of a twin-kind resource is a view of (`d`: the host description, format translated).
static TwinWant uav_twin_want(const Resource* r, const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d) {
    if (!twin_kind(r) ||
        (d.ViewDimension != host::D3D12_UAV_DIMENSION_TEXTURE2D && d.ViewDimension != host::D3D12_UAV_DIMENSION_TEXTURE2DARRAY))
        return TwinWant::None;
    const UINT plane = d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE2D ? d.Texture2D.PlaneSlice : d.Texture2DArray.PlaneSlice;
    const bool eight = d.Format == host::DXGI_FORMAT_R8_UINT || d.Format == host::DXGI_FORMAT_R8_UNORM ||
                       d.Format == host::DXGI_FORMAT_R8_SINT || d.Format == host::DXGI_FORMAT_R8_SNORM ||
                       d.Format == host::DXGI_FORMAT_R8_TYPELESS || d.Format == host::DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    if (is_d16s8(r) && (plane == 1 || eight)) return TwinWant::Stencil;
    if (is_d32s8(r) && (plane == 1 || eight)) return TwinWant::D32Stencil;
    return plane == 0 && (r->flags & 0x4) ? TwinWant::Depth : TwinWant::None;
}
// A UAV format on a depth twin (R16_TYPELESS: texel 2, R32_TYPELESS: texel 4): the twin's family only (another format
// is no valid host view of it). The console's depth-plane format of D32_FLOAT_S8X24_UINT (R32_FLOAT_X8X24_TYPELESS) is
// the twin's R32_FLOAT: the same 32 bits of the same plane.
static bool twin_view_format(host::DXGI_FORMAT* f, uint8_t texel) {
    if (texel == 4 && *f == host::DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) *f = host::DXGI_FORMAT_R32_FLOAT;
    switch (*f) {
    case host::DXGI_FORMAT_R16_UINT: case host::DXGI_FORMAT_R16_UNORM: case host::DXGI_FORMAT_R16_SINT:
    case host::DXGI_FORMAT_R16_SNORM: case host::DXGI_FORMAT_R16_FLOAT: case host::DXGI_FORMAT_R16_TYPELESS:
        return texel == 2;
    case host::DXGI_FORMAT_R32_UINT: case host::DXGI_FORMAT_R32_SINT: case host::DXGI_FORMAT_R32_FLOAT:
    case host::DXGI_FORMAT_R32_TYPELESS:
        return texel == 4;
    default: return false;
    }
}
// Before the begin of uav_write (never in a redo): the resource realised and the twin its view needs made.
static void uav_twins_first(ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) {
    Resource* r = static_cast<Resource*>(resource);
    if (!twin_kind(r) || t_redo || twin_make_in_body() ||
        (desc && desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D && desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2DARRAY) ||
        !host_for_view(resource))
        return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC default_desc{};
    if (!desc) {
        if (!uav_default_desc(r, &default_desc)) return;
        desc = &default_desc;
    }
    host::D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    memcpy(&d, desc, sizeof *desc);
    d.Format = host_format(desc->Format);
    switch (uav_twin_want(r, d)) {
    case TwinWant::Depth: twin_depth(r); break;
    case TwinWant::Stencil: twin_stencil(r); break;
    default: break;
    }
}
// Before the begin of srv_write: the stencil home of a stencil view (120) of a D16_UNORM_S8_UINT texture.
static void srv_twins_first(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
    Resource* r = static_cast<Resource*>(resource);
    if (!desc || (unsigned)desc->Format != kX16G8 || !is_d16s8(r) || t_redo || twin_make_in_body() ||
        (desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D && desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY) ||
        placed_cpu_texture(r) || !host_for_view(resource))
        return;
    twin_stencil(r);
}

// The console's bytes of a shader resource view: 32 for texture views, 16 for buffer views. An acceleration structure's
// and a null view's size is not documented: they get the 16-byte form (AUDIT-fable-3 NIT), the fewer of the title's bytes;
// so does a view without a description of a buffer resource (a buffer view) or of none.
static bool srv_sixteen(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
    if (desc)
        return desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
               desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    return !resource || static_cast<Resource*>(resource)->dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
}
// srvfix: XL_TITLE_NULL_ANY=0 (control only): the title's own null SRVs keep the class of their format alone, as before
// (a float-declared read of the title's null R32_UINT view is refused as "float typed SRV bound to an unsigned integer
// view"). Counted: title null SRVs written (stats line "typed views", XsTestCounter "title_null_srvs").
static const bool g_title_null_any = [] {
    wchar_t v[4];
    return !(GetEnvironmentVariableW(L"XL_TITLE_NULL_ANY", v, 4) == 1 && v[0] == L'0');
}();
std::atomic<uint64_t> g_title_null_srvs;
// srvfix2 S4 (audit srvfix): a title null SRV is TitleNull (either class) only where 0s in every channel are certain on
// the console and the host alike: with a description (without one the host's view is the layer's R32_UINT stand-in of
// "a null view without a description"), not an acceleration structure (no texels), and no channel forced to 1 by the
// component mapping (D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 = 5; the host's null descriptor reads 0 there, measured
// on the RTX 5080 and the iGPU, so its class would not be the console's).
static bool title_null_reads_zero(const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
    if (!desc || desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) return false;
    for (unsigned c = 0; c < 4; c++)
        if (((desc->Shader4ComponentMapping >> (3 * c)) & 7) == 5) return false;
    return true;
}
static void srv_write(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    const bool title_null = !resource && g_title_null_any && title_null_reads_zero(desc);   // (srvfix2 S4: before desc changes)
    srv_twins_first(resource, desc);   // (S1/N1: before the begin; nothing below makes a twin)
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (!host_slot(dest, &slot, &written, 1, srv_sixteen(resource, desc) ? Begin::Self16 : Begin::Self)) {
        return;
    }
    static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == sizeof(host::D3D12_SHADER_RESOURCE_VIEW_DESC));
    host::D3D12_SHADER_RESOURCE_VIEW_DESC d;
    if (resource && placed_cpu_texture(static_cast<Resource*>(resource))) {
        placed_cpu_srv(static_cast<Resource*>(resource), desc, dest, slot, written);
        return;
    }
    if (desc) {
        memcpy(&d, desc, sizeof d);
        d.Format = host_format(desc->Format);
        if ((desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && desc->Texture2D.ResourceMinLODClamp != 0.0f) ||
            (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.ResourceMinLODClamp != 0.0f))
            g_srv_min_lod_clamp++;
    }
    host::ID3D12Resource* h = host_for_view(resource);
    // A buffer view of a dword kind (structured, raw, R32_TYPELESS) is a dword view (xs_dword_view.h); typed ones stay.
    const DwordOrigin dword_kind = desc && d.ViewDimension == host::D3D12_SRV_DIMENSION_BUFFER
        ? dword_origin(desc->Buffer.StructureByteStride, desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW, d.Format) : kDwordTyped;
    DwordSpan dword_rule = DwordSpan::Ok;
    if (dword_kind != kDwordTyped && h) {
        DwordView v;
        dword_rule = created_dword_view(static_cast<Resource*>(resource), h, dword_kind, desc->Buffer.StructureByteStride,
                                        desc->Buffer.FirstElement, desc->Buffer.NumElements, &v);
        if (desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING && !t_redo)
            g_dword_mapping.fetch_add(1, std::memory_order_relaxed);
        if (dword_rule == DwordSpan::Ok) dword_srv_desc(&d, v);
    }
    // D16_UNORM_S8_UINT (xs_resource.cpp host_format): the host texture is R16_TYPELESS; a view without a description
    // reads its depth plane as R16_UNORM (all mips, all slices), as the console's default view does.
    const Resource* rr = static_cast<const Resource*>(resource);
    if (!desc && h && is_d16s8(rr)) {
        memset(&d, 0, sizeof d);
        d.Format = host::DXGI_FORMAT_R16_UNORM;
        d.Shader4ComponentMapping = 0x1688;   // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
        if (rr->depth_or_array > 1) {
            d.ViewDimension = host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipLevels = (UINT)-1;
            d.Texture2DArray.ArraySize = rr->depth_or_array;
        } else {
            d.ViewDimension = host::D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = (UINT)-1;
        }
        desc = (const D3D12_SHADER_RESOURCE_VIEW_DESC*)&d;   // (only its being non-null matters below)
    }
    const char* bad = nullptr;
    uint32_t dred_twin = 0;   // XL_D3D_DRED: a view of the stencil home (title depth format | R8_TYPELESS << 16)
    if (resource && !h) {
        bad = "the resource has no host object";
        placed_census_view(rr->address, kCensusSrv);
    } else if (desc && (unsigned)desc->Format == kX16G8 &&
               !(is_d16s8(rr) && (d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2D ||
                                  d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY) &&
                 stencil_view(const_cast<Resource*>(rr), &d, &h))) {
        bad = "the stencil plane of a D16_UNORM_S8_UINT texture (the host's texture is its depth plane alone)";
        if (!t_redo) d16s8_counters.stencil_views.fetch_add(1, std::memory_order_relaxed);
    } else if (desc && (unsigned)desc->Format == kX16G8) {
        // backed by the stencil home (stencil_view rewrote the description and the resource)
        dred_twin = rr->format | (uint32_t)host::DXGI_FORMAT_R8_TYPELESS << 16;
    } else if (dword_kind != kDwordTyped && h && dword_rule != DwordSpan::Ok) {
        bad = dword_rule == DwordSpan::NotOn4 ? "a dword view not on 4 bytes" : dword_rule == DwordSpan::Huge
            ? "a dword view of 4 GiB or more" : "a dword view that does not fit its host buffer or title resource (offset, length)";
    } else if (desc && h && d.ViewDimension == host::D3D12_SRV_DIMENSION_BUFFER && dword_kind == kDwordTyped &&
               !buffer_view_place(static_cast<Resource*>(resource), h, d.Format, d.Buffer.StructureByteStride, false,
                                  &d.Buffer.FirstElement, d.Buffer.NumElements)) {
        bad = "a buffer view that does not fit its host buffer (element size, offset, length)";
    } else if (desc && d.ViewDimension != host::D3D12_SRV_DIMENSION_BUFFER &&
               d.ViewDimension != host::D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        const host::DXGI_FORMAT resource_format = h ? h->GetDesc().Format : host::DXGI_FORMAT_UNKNOWN;
        // The array descriptor stores FirstArraySlice where Texture2D stores PlaneSlice.
        UINT plane = d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.PlaneSlice
                   : d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2D      ? d.Texture2D.PlaneSlice : 0;
        if (h && d.Format != host::DXGI_FORMAT_UNKNOWN) {
            d.Format = plane_format(d.Format, resource_format, &plane);
            if (d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2D) {
                d.Texture2D.PlaneSlice = plane;
            } else if (d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                d.Texture2DArray.PlaneSlice = plane;
            }
        }
        const bool planar = resource_format == host::DXGI_FORMAT_R32G8X24_TYPELESS ||
                            resource_format == host::DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                            resource_format == host::DXGI_FORMAT_R24G8_TYPELESS ||
                            resource_format == host::DXGI_FORMAT_D24_UNORM_S8_UINT;
        if (plane && !planar) {
            bad = "a plane other than the first of a one-plane texture (on the console: GPU metadata)";
        } else if (d.Format == host::DXGI_FORMAT_UNKNOWN && desc->Format != DXGI_FORMAT_UNKNOWN) {
            bad = "a console-only format";
        } else if (d.Format == host::DXGI_FORMAT_UNKNOWN && h && resource_format >= host::DXGI_FORMAT_R32G32B32A32_TYPELESS &&
                   !format_usable(resource_format, V_SRV)) {
            bad = "the resource's format is typeless and the view names none";
        } else if (d.Format != host::DXGI_FORMAT_UNKNOWN && !format_usable(d.Format, V_SRV)) {
            bad = "the host cannot read this format in shaders";
        }
        if (g_dred_markers && h && d.ViewDimension == host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
            desc->Texture2DArray.FirstArraySlice && !desc->Texture2DArray.PlaneSlice) {
            XS_FIRST(32, "d3d12_xs array SRV: title %#llx host %p format %u first slice %u count %u plane %u -> %u, %s",
                     rr->address, h, (unsigned)desc->Format, desc->Texture2DArray.FirstArraySlice,
                     desc->Texture2DArray.ArraySize, desc->Texture2DArray.PlaneSlice, plane, bad ? bad : "backed");
        }
    } else if (!desc && !h) {
        bad = "a null view without a description";
    }
    if (bad) {
        null_view_said(V_SRV, bad, desc ? (unsigned)desc->Format : 0, (unsigned)d.Format);
        null_srv_desc(&d, desc ? d.ViewDimension : host::D3D12_SRV_DIMENSION_TEXTURE2D);
        h = nullptr;
        desc = (const D3D12_SHADER_RESOURCE_VIEW_DESC*)&d;   // (only its being non-null matters below)
    }
    if (!h && dword_kind != kDwordTyped) {
        null_dword_srv(&d);   // a null stand-in of a dword kind (the layer's, or the title's own null view) is a null dword view
        if (!t_redo) g_dword_written[kDwordNull].fetch_add(1, std::memory_order_relaxed);
    }
    if (!desc && h) {
        const auto format = h->GetDesc().Format;
        const int channels = known_float_channels(format);
        write_float_bits(written.heap, written.entry, 1, 0, 0, channels == 0, channels == 1, 0, 0, 0, false,
                         decoded_float_format(format));
    } else if (desc) {
        if (h && d.Format == host::DXGI_FORMAT_UNKNOWN && d.ViewDimension != host::D3D12_SRV_DIMENSION_BUFFER &&
            d.ViewDimension != host::D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            auto inferred = d;
            inferred.Format = h->GetDesc().Format;
            note_float_view(written.heap, written.entry, inferred, true);
        } else {
            note_float_view(written.heap, written.entry, d, h != nullptr);
        }
    }
    if (title_null) {
        // srvfix: the title's own null view reads 0s in either class (xs_float_views.h TitleNull; srvfix2 S4: only with a
        // description, not an acceleration structure, no channel forced to 1); published after its class bits
        // (note_float_view withdrew the mark first)
        write_float_plane(written.heap, written.entry, 1, 1, TitleNull);
        if (!t_redo) g_title_null_srvs.fetch_add(1, std::memory_order_relaxed);
    }
    XS_PROBE_CALL("create_srv: CreateShaderResourceView", h, desc ? d.Format : 0, desc ? d.ViewDimension : 0, desc ? d.Texture2D.MostDetailedMip | (uint64_t)d.Texture2D.MipLevels << 32 : 0, g_host.device->CreateShaderResourceView(h, desc ? &d : nullptr, slot));
    uint64_t title_bytes_at = 0;
    if (g_dred_markers) {
        if (h && desc && dword_view(d)) {
            auto* r = static_cast<Resource*>(resource);
            title_bytes_at = r->address + (d.Buffer.FirstElement * 4 - resource_buffer_offset(r));
        }
        if (!h) dred_twin = 0;
        if (dred_twin && !t_redo) twin_counters.dred_twin_views.fetch_add(1, std::memory_order_relaxed);   // (once per view)
        dred::write(slot, h, desc ? &d : nullptr, title_bytes_at, dred_twin);
    }
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}
static void D3DAPI create_srv(ID3D12Device*, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    plain_write([&] { srv_write(resource, desc, dest); });
}

static void uav_write(ID3D12Resource* resource, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    const bool buffer = desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    uint32_t begun = 0;   // a buffer UAV: the begin of its write (the write protocol; S1: before its alias kinds are cleared)
    if (!buffer) uav_twins_first(resource, desc);   // (S1/N1: before the begin; nothing below makes a twin)
    if (!host_slot(dest, &slot, &written, 1, buffer ? Begin::Write : Begin::Self, ~0u, &begun)) {
        return;
    }
    if (buffer) {
        write_float_bits(written.heap, written.entry, 1);
        test_stall(g_test_begin_stall_us);
    }
    host::D3D12_UNORDERED_ACCESS_VIEW_DESC d{};   // the host's has grown a member; ours is its beginning
    if (desc) {
        memcpy(&d, desc, sizeof *desc);
        d.Format = host_format(desc->Format);
    }
    host::ID3D12Resource* h = host_for_view(resource);
    host::ID3D12Resource* c = host_for_view(counter);
    // A UAV of a depth resource is a view of its twin (xs_twin.cpp): the depth plane's colour twin, or for an 8-bit view
    // or plane 1 of a D16_UNORM_S8_UINT texture its stencil home. Same mips and slices: the view's own range applies.
    // Without a description (the resource's own format, mip 0, every slice) the view is described here first. The twin
    // was made before the begin (uav_twins_first); here it is looked up only, in a redo under the stripe too.
    D3D12_UNORDERED_ACCESS_VIEW_DESC default_desc{};
    if (h && !desc && twin_kind(static_cast<const Resource*>(resource)) &&
        uav_default_desc(static_cast<const Resource*>(resource), &default_desc)) {
        desc = &default_desc;
        memcpy(&d, desc, sizeof *desc);
        d.Format = host_format(default_desc.Format);
    }
    const char* twin_bad = nullptr;
    uint32_t dred_twin = 0;   // XL_D3D_DRED: the view is a twin's (title depth format | twin host format << 16)
    if (h && desc && twin_kind(static_cast<const Resource*>(resource))) {
        Resource* r = static_cast<Resource*>(resource);
        const TwinWant want = uav_twin_want(r, d);
        if (want == TwinWant::D32Stencil) {
            // TODO: the stencil plane of a D32_FLOAT_S8X24 depth has no twin (its host depth has a real stencil plane:
            // a stencil twin would need copies of plane 1 at the title's UAV layout changes, as the depth twin's)
            twin_bad = "the stencil plane of a D32_FLOAT_S8X24_UINT depth (no stencil twin yet)";
        } else if (want != TwinWant::None) {
            if (twin_make_in_body()) {
                want == TwinWant::Stencil ? twin_stencil(r) : twin_depth(r);   // (the control: made here, as before)
            }
            const TwinPair p = twin_find(r);
            host::ID3D12Resource* twin = want == TwinWant::Stencil ? p.stencil : p.depth;
            if (twin && want == TwinWant::Depth && !twin_view_format(&d.Format, p.texel)) {
                twin_bad = "a view format outside the depth plane's colour family (R16 / R32)";
            } else if (twin) {
                if (!t_redo || twin_make_in_body()) {
                    (want == TwinWant::Stencil ? twin_counters.stencil_uav_views : twin_counters.uav_views)
                        .fetch_add(1, std::memory_order_relaxed);
                }
                (d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE2D ? d.Texture2D.PlaneSlice : d.Texture2DArray.PlaneSlice) = 0;
                h = twin;
                dred_twin = r->format | (uint32_t)(want == TwinWant::Stencil ? host::DXGI_FORMAT_R8_TYPELESS
                                                   : p.texel == 4            ? host::DXGI_FORMAT_R32_TYPELESS
                                                                             : host::DXGI_FORMAT_R16_TYPELESS) << 16;
            }
            // (no twin: it could not be made, or is gone; the host depth below gives the first pass's null view by name)
        }
    }
    RawUav alias_failure = RawUav::Original;
    if (c && buffer) {
        // A counter that is a range of a larger host buffer: its offset in it (the host wants 4 KiB placement).
        const Resource* cr = static_cast<Resource*>(counter);
        const Region* g = region_at(cr->region);
        d.Buffer.CounterOffsetInBytes += g && g->owner != cr ? cr->address - g->base : 0;
        if (!d.Buffer.StructureByteStride || (d.Buffer.CounterOffsetInBytes & 4095)) {
            g_buffer_views_misfit++;
            c = nullptr;
            d.Buffer.CounterOffsetInBytes = 0;
        }
    }
    // A buffer view of a dword kind (structured with or without a counter, raw, R32_TYPELESS) is a dword view
    // (xs_dword_view.h); the host counter stays attached exactly when the rule above kept it (gate M1: a counter needs a
    // structured view, not a particular stride). Typed views stay typed.
    const DwordOrigin dword_kind = desc && buffer
        ? dword_origin(desc->Buffer.StructureByteStride, desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW, d.Format) : kDwordTyped;
    DwordSpan dword_rule = DwordSpan::Ok;
    if (dword_kind != kDwordTyped && h) {
        DwordView v;
        dword_rule = created_dword_view(static_cast<Resource*>(resource), h, dword_kind, desc->Buffer.StructureByteStride,
                                        desc->Buffer.FirstElement, desc->Buffer.NumElements, &v);
        if (dword_rule == DwordSpan::Ok) {
            const UINT64 counter_offset = c ? d.Buffer.CounterOffsetInBytes : 0;
            dword_uav_desc(&d, v);
            d.Buffer.CounterOffsetInBytes = counter_offset;
        }
    }
    const char* bad = nullptr;
    if (twin_bad) {
        bad = twin_bad;
        if (!t_redo) {
            const Resource* r = static_cast<const Resource*>(resource);
            XS_FIRST(8, "d3d12_xs twin: a UAV of depth %p (title %#llx, %llu x %u, format %u, flags %#x; view format %u) becomes "
                     "a null view: %s", r, (unsigned long long)r->address, (unsigned long long)r->width, (unsigned)r->height,
                     (unsigned)r->format, r->flags, desc ? (unsigned)desc->Format : 0u, twin_bad);
        }
    } else if (resource && !h) {
        bad = "the resource has no host object";
        placed_census_view(static_cast<Resource*>(resource)->address, kCensusUav);
    } else if (dword_kind != kDwordTyped && h && dword_rule != DwordSpan::Ok) {
        bad = dword_rule == DwordSpan::NotOn4 ? "a dword view not on 4 bytes" : dword_rule == DwordSpan::Huge
            ? "a dword view of 4 GiB or more" : "a dword view that does not fit its host buffer or title resource (offset, length)";
        alias_failure = dword_alias_failure(dword_rule);
    } else if (desc && h && d.ViewDimension == host::D3D12_UAV_DIMENSION_BUFFER && dword_kind == kDwordTyped &&
               !buffer_view_place(static_cast<Resource*>(resource), h, d.Format, d.Buffer.StructureByteStride, false,
                                  &d.Buffer.FirstElement, d.Buffer.NumElements)) {
        bad = "a buffer view that does not fit its host buffer (element size, offset, length)";
        alias_failure = !d.Buffer.NumElements ? RawUav::Unbacked : RawUav::Extent;
    } else if (h && !(h->GetDesc().Flags & host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        bad = "the host resource takes no unordered access (a depth resource, or the flag was not given)";
    } else if (desc && d.ViewDimension == host::D3D12_UAV_DIMENSION_BUFFER && dword_kind == kDwordTyped &&
               d.Format != host::DXGI_FORMAT_UNKNOWN && !format_usable(d.Format, V_UAV)) {
        g_typed_buffer_uavs_refused.fetch_add(1, std::memory_order_relaxed);
        bad = "the host has no typed unordered access in this format (a typed buffer view)";
        alias_failure = RawUav::Unsupported;
    } else if (desc && d.ViewDimension != host::D3D12_UAV_DIMENSION_BUFFER) {
        if (d.Format == host::DXGI_FORMAT_UNKNOWN) {
            bad = "a console-only or missing format";
        } else if (!format_usable(d.Format, V_UAV)) {
            bad = "the host has no typed unordered access in this format";
        } else if (h && d.ViewDimension == host::D3D12_UAV_DIMENSION_TEXTURE2D && d.Texture2D.PlaneSlice) {
            bad = "a plane other than the first";
        }
    } else if (!desc && !h) {
        bad = "a null view without a description";
    }
    if (bad) {
        null_view_said(V_UAV, bad, desc ? (unsigned)desc->Format : 0, (unsigned)d.Format);
        null_uav_desc(&d, desc ? d.ViewDimension : host::D3D12_UAV_DIMENSION_TEXTURE2D);
        h = c = nullptr;
        desc = (const D3D12_UNORDERED_ACCESS_VIEW_DESC*)&d;
        // (the layer's null stand-in of a title view that names memory: its stores would land on the console, so a
        // translation that writes it raw is refused as before: the alias kind says unbacked, not "a raw view")
        if (dword_kind != kDwordTyped && alias_failure == RawUav::Original) alias_failure = RawUav::Unbacked;
    }
    if (!h) {
        c = nullptr;
        if (dword_kind != kDwordTyped) {
            null_dword_uav(&d);   // a null stand-in of a dword kind (the layer's, or the title's own null view)
            if (!t_redo) g_dword_written[kDwordNull].fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        // A buffer UAV's host view and the end of its publication under the entry's stripe (the write protocol): written
        // only while no later writer began (else that one writes after this one).
        std::optional<EntryLock> lock;
        bool current = true;
        if (buffer) {
            lock.emplace(written.heap, written.entry);
            current = !written.heap->tag_gen || write_current(written.heap, written.entry, begun);
        }
        if (current) {
            XS_PROBE_CALL("create_uav: CreateUnorderedAccessView", h, desc ? d.Format : 0, desc ? d.ViewDimension : 0, c, g_host.device->CreateUnorderedAccessView(h, c, desc ? &d : nullptr, slot));
            if (g_dred_markers) {
                if (!h) dred_twin = 0;   // (a twin's view made null below the twin choice)
                if (dred_twin && !t_redo) twin_counters.dred_twin_views.fetch_add(1, std::memory_order_relaxed);   // (once per view)
                dred::write(slot, h, desc ? &d : nullptr, c, buffer && resource ? static_cast<Resource*>(resource)->address : 0,
                            dred_twin);
            }
            if (desc) note_uav_channels(written, h, d, bad ? UavNull::Layer : !resource ? UavNull::Title : UavNull::None);
            else if (h) {
                const auto resource_desc = h->GetDesc();
                host::D3D12_UNORDERED_ACCESS_VIEW_DESC inferred{};
                inferred.Format = resource_desc.Format;
                if (resource_desc.Dimension == host::D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                    inferred.ViewDimension = host::D3D12_UAV_DIMENSION_TEXTURE3D;
                else if (resource_desc.Dimension == host::D3D12_RESOURCE_DIMENSION_TEXTURE2D && resource_desc.DepthOrArraySize == 1)
                    inferred.ViewDimension = host::D3D12_UAV_DIMENSION_TEXTURE2D;
                note_uav_channels(written, h, inferred);
            }
            if (buffer) {
                alias_write(written.heap, written.entry, h, d,
                            counter_blocks_alias(counter != nullptr, c != nullptr, h, d) ? RawUav::Counter : alias_failure,
                            !resource && !bad && desc);   // (the title's own null view: no resource, no refusal of ours)
                const uint32_t bits = counter ? 0 : d16_uint_bits(h, d, !resource && !bad && desc);
                test_stall(g_test_end_stall_us);
                uint64_t at = 0, bytes = 0;
                if (h && desc && resource)
                    title_buffer_range(static_cast<Resource*>(resource)->address, desc->Format, desc->Buffer.FirstElement,
                                       desc->Buffer.NumElements, desc->Buffer.StructureByteStride,
                                       (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0, &at, &bytes);
                if (written.heap->tag_gen) end_buffer_uav(written, begun, bits, at, bytes);
            }
        }
    }
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}
// A buffer UAV is a write with proof (begin, stripe, end); a texture UAV one without (plain_write looks again).
static void D3DAPI create_uav(ID3D12Device*, ID3D12Resource* resource, ID3D12Resource* counter,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    plain_write([&] { uav_write(resource, counter, desc, dest); });
}

static void D3DAPI create_rtv(ID3D12Device*, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    g_target_views_written.fetch_add(1);   // BEFORE the host write (a list cut after its targets were set: xs_cut.cpp)
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (!host_slot(dest, &slot, &written)) {
        return;
    }
    host::D3D12_RENDER_TARGET_VIEW_DESC d;
    if (desc) {
        memcpy(&d, desc, sizeof d);
        d.Format = host_format(desc->Format);
    }
    host::ID3D12Resource* h = host_for_view(resource);
    const char* bad = nullptr;
    if (!h) {
        bad = resource ? "the resource has no host object" : "a null view";
    } else if (!(h->GetDesc().Flags & host::D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        bad = "the host resource is no render target";
    } else if (desc && d.Format == host::DXGI_FORMAT_UNKNOWN && desc->Format != DXGI_FORMAT_UNKNOWN) {
        bad = "a console-only format";
    } else if (desc && d.Format != host::DXGI_FORMAT_UNKNOWN && !format_usable(d.Format, V_RTV)) {
        bad = "the host cannot render to this format";
    }
    if (bad) {
        if (resource) {
            null_view_said(V_RTV, bad, desc ? (unsigned)desc->Format : 0, (unsigned)d.Format);
        }
        memset(&d, 0, sizeof d);
        d.Format = host::DXGI_FORMAT_R8G8B8A8_UNORM;
        d.ViewDimension = host::D3D12_RTV_DIMENSION_TEXTURE2D;
        h = nullptr;
        desc = (const D3D12_RENDER_TARGET_VIEW_DESC*)&d;
    }
    XS_PROBE_CALL("create_rtv: CreateRenderTargetView", h, desc ? d.Format : 0, desc ? d.ViewDimension : 0, 0, g_host.device->CreateRenderTargetView(h, desc ? &d : nullptr, slot));
}

static void D3DAPI create_dsv(ID3D12Device*, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    g_target_views_written.fetch_add(1);
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (!host_slot(dest, &slot, &written)) {
        return;
    }
    host::D3D12_DEPTH_STENCIL_VIEW_DESC d;
    if (desc) {
        memcpy(&d, desc, sizeof d);
        d.Format = host_format(desc->Format);
    }
    host::ID3D12Resource* h = host_for_view(resource);
    // D16_UNORM_S8_UINT (xs_resource.cpp host_format): the host texture is R16_TYPELESS and its depth view D16_UNORM; a
    // view without a format names it; the read-only-stencil flag has no plane to apply to on the host.
    const Resource* rr = static_cast<const Resource*>(resource);
    const bool d16s8 = h && is_d16s8(rr);
    if (d16s8 && (!desc || desc->Format == DXGI_FORMAT_UNKNOWN)) {
        if (!desc) {
            memset(&d, 0, sizeof d);
            if (rr->depth_or_array > 1) {
                d.ViewDimension = host::D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray.ArraySize = rr->depth_or_array;
            } else {
                d.ViewDimension = host::D3D12_DSV_DIMENSION_TEXTURE2D;
            }
            desc = (const D3D12_DEPTH_STENCIL_VIEW_DESC*)&d;   // (only its being non-null matters below)
        }
        d.Format = host::DXGI_FORMAT_D16_UNORM;
    }
    if (d16s8 && (d.Flags & host::D3D12_DSV_FLAG_READ_ONLY_STENCIL)) {
        d.Flags = (host::D3D12_DSV_FLAGS)(d.Flags & ~host::D3D12_DSV_FLAG_READ_ONLY_STENCIL);
        d16s8_counters.dsv_flags.fetch_add(1, std::memory_order_relaxed);
    }
    const char* bad = nullptr;
    if (!h) {
        bad = resource ? "the resource has no host object" : "a null view";
    } else if (!(h->GetDesc().Flags & host::D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        bad = "the host resource is no depth stencil";
    } else if (desc && d.Format == host::DXGI_FORMAT_UNKNOWN && desc->Format != DXGI_FORMAT_UNKNOWN) {
        bad = "a console-only format";
    } else if (desc && d.Format == host::DXGI_FORMAT_UNKNOWN && !format_usable(h->GetDesc().Format, V_DSV)) {
        bad = "no format, and the resource's is typeless";
    } else if (desc && d.Format != host::DXGI_FORMAT_UNKNOWN && !format_usable(d.Format, V_DSV)) {
        bad = "the host cannot use this format for depth";
    }
    if (bad) {
        if (resource) {
            null_view_said(V_DSV, bad, desc ? (unsigned)desc->Format : 0, (unsigned)d.Format);
        }
        memset(&d, 0, sizeof d);
        d.Format = host::DXGI_FORMAT_D32_FLOAT;
        d.ViewDimension = host::D3D12_DSV_DIMENSION_TEXTURE2D;
        h = nullptr;
        desc = (const D3D12_DEPTH_STENCIL_VIEW_DESC*)&d;
    }
    d16s8_dsv_mark(written.heap, written.entry, d16s8 && !bad);
    if (h && resource && d.ViewDimension == host::D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
        // ArraySize -1 (UINT_MAX): every slice from the first, as on the console; the host's view gets the count
        const uint32_t slices = static_cast<Resource*>(resource)->depth_or_array, first = d.Texture2DArray.FirstArraySlice;
        if (first < slices && d.Texture2DArray.ArraySize > slices - first) {
            d.Texture2DArray.ArraySize = slices - first;
        }
    }
    // The view's texture and range, for the stencil part of its clears (the stencil home, xs_twin.cpp).
    if (d16s8 && !bad && (d.ViewDimension == host::D3D12_DSV_DIMENSION_TEXTURE2D ||
                          d.ViewDimension == host::D3D12_DSV_DIMENSION_TEXTURE2DARRAY)) {
        DsvStencilTarget t;
        t.r = static_cast<Resource*>(resource);
        if (d.ViewDimension == host::D3D12_DSV_DIMENSION_TEXTURE2D) {
            t.mip = d.Texture2D.MipSlice;
            t.count = 1;
        } else {
            t.mip = d.Texture2DArray.MipSlice;
            t.first = d.Texture2DArray.FirstArraySlice;
            t.count = d.Texture2DArray.ArraySize;
        }
        // ArraySize -1 (UINT_MAX): every slice from the first; a range past the end is cut at it (audit NIT)
        const uint32_t slices = t.r ? t.r->depth_or_array : 0;
        t.count = t.first >= slices ? 0 : t.count > slices - t.first ? slices - t.first : t.count;
        d16s8_dsv_target_set(written.heap, written.entry, &t);
    } else {
        d16s8_dsv_target_set(written.heap, written.entry, nullptr);
    }
    XS_PROBE_CALL("create_dsv: CreateDepthStencilView", h, desc ? d.Format : 0, desc ? d.ViewDimension : 0, 0, g_host.device->CreateDepthStencilView(h, desc ? &d : nullptr, slot));
}

static void D3DAPI create_sampler(ID3D12Device*, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (desc && host_slot(dest, &slot, &written)) {
        g_host_samplers.fetch_add(1, std::memory_order_relaxed);
        g_host.device->CreateSampler((const host::D3D12_SAMPLER_DESC*)desc, slot);
        fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
}

// The console's own sampler description: the filters one by one instead of the PC's packed filter, and tuning of
// the console GPU's sampling (performance, min-mip slopes) that has no host counterpart.
static void D3DAPI create_sampler_x(ID3D12Device*, const D3D12XBOX_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (!desc || !host_slot(dest, &slot, &written)) {
        return;
    }
    const bool aniso = desc->FilterMag >= D3D12XBOX_TEXTURE_XY_FILTER_ANISO_POINT ||
                       desc->FilterMin >= D3D12XBOX_TEXTURE_XY_FILTER_ANISO_POINT;
    const bool compare = desc->ComparisonFunc != 0 && desc->ComparisonFunc != D3D12_COMPARISON_FUNC_NEVER &&
                         desc->ComparisonFunc != D3D12_COMPARISON_FUNC_ALWAYS;
    // The PC's filter: bit 0 mip linear, bit 2 mag linear, bit 4 min linear, 0x55 anisotropic, then the reduction
    // (comparison 0x80, minimum 0x100, maximum 0x180).
    UINT filter = aniso ? 0x55
                        : ((desc->FilterMip == D3D12XBOX_TEXTURE_MIP_FILTER_LINEAR ? 0x1 : 0) |
                           ((desc->FilterMag & 1) ? 0x4 : 0) | ((desc->FilterMin & 1) ? 0x10 : 0));
    filter |= compare ? 0x80 : desc->FilterMode == D3D12XBOX_TEXTURE_FILTER_MODE_MIN ? 0x100
                               : desc->FilterMode == D3D12XBOX_TEXTURE_FILTER_MODE_MAX ? 0x180 : 0;
    auto address = [](D3D12_TEXTURE_ADDRESS_MODE mode) {
        // The console's border variants: the nearest host mode.
        return mode == D3D12XBOX_TEXTURE_ADDRESS_MODE_HALF_BORDER ? host::D3D12_TEXTURE_ADDRESS_MODE_BORDER
               : mode >= D3D12XBOX_TEXTURE_ADDRESS_MODE_MIRROR_ONCE_BORDER ? host::D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
               : (host::D3D12_TEXTURE_ADDRESS_MODE)mode;
    };
    host::D3D12_SAMPLER_DESC d{};
    d.Filter = (host::D3D12_FILTER)filter;
    d.AddressU = address(desc->AddressU);
    d.AddressV = address(desc->AddressV);
    d.AddressW = address(desc->AddressW);
    d.MipLODBias = desc->MipLODBias;
    d.MaxAnisotropy = aniso ? (desc->MaxAnisotropy < 1 ? 1 : desc->MaxAnisotropy > 16 ? 16 : desc->MaxAnisotropy) : 1;
    d.ComparisonFunc = compare ? (host::D3D12_COMPARISON_FUNC)desc->ComparisonFunc : host::D3D12_COMPARISON_FUNC_NEVER;
    memcpy(d.BorderColor, desc->BorderColor, sizeof d.BorderColor);
    d.MinLOD = desc->MinLOD;
    d.MaxLOD = desc->FilterMip == D3D12XBOX_TEXTURE_MIP_FILTER_NONE ? desc->MinLOD : desc->MaxLOD;
    XS_FIRST(8, "d3d12_xs: CreateSamplerX(mag %u min %u mip %u z %u mode %u, address %d %d %d, lod %.1f..%.1f bias %.2f, "
                "anisotropy %u, compare %d, flags %#x) -> host filter %#x",
             desc->FilterMag, desc->FilterMin, desc->FilterMip, desc->FilterZ, desc->FilterMode, (int)desc->AddressU,
             (int)desc->AddressV, (int)desc->AddressW, desc->MinLOD, desc->MaxLOD, desc->MipLODBias, desc->MaxAnisotropy,
             (int)desc->ComparisonFunc, (unsigned)desc->Flags, filter);
    if (desc->Flags & D3D12XBOX_SAMPLER_FLAG_DISABLE_CUBEMAP_WRAP) {
        g_samplers_cube_clamp++;
        XS_FIRST(4, "d3d12_xs: CreateSamplerX with DISABLE_CUBEMAP_WRAP: a translated cube sample through it filters "
                    "seamlessly on the host, the console clamps at the face edges");
    }
    g_host_samplers.fetch_add(1, std::memory_order_relaxed);
    g_host.device->CreateSampler(&d, slot);   // (the mirror of a visible heap: copies out of it read there)
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
}

// Guest copies of buffer UAVs at a table's bind, by outcome (descriptor_tags_log; per frame and the most in one frame).
enum BufferSync : uint8_t {
    kSyncPublished, kSyncReused, kSyncRefusedMemo, kSyncUnavailable, kSyncSelf, kSyncMoved, kSyncCopyFailed, kSyncBusy,
    kSyncLost, kSyncSelfOther, kSyncKinds
};
static const char* const kBufferSyncNames[kSyncKinds] = {
    "published (host copy)", "reused (the same words again: nothing to do)",
    "refused again (the same refused words: nothing to do)",
    "refused: the publication named is not the source's now (stale, gone, invalid or saturated)",
    "an older publication of the entry itself (tagged again, its host view kept)",
    "refused: the source was rewritten during the copy (the entry keeps its view)",
    "refused: no host copy could be made (outside the host heap)",
    "left to a write of the title's in progress",
    "invalid: the title stored into the entry during the bind (its bytes kept, resolved at the next bind)",
    "refused: an older publication of the entry itself that names another view (its host view kept)"};
// The counts (and the API's descriptor copies, calls and entries): one cache line per thread (night4fix NIT: one shared
// counter per outcome was a contended atomic on every bind); threads past the 63rd share the last line with atomic adds.
// The most in one frame is taken at each present (descriptor_frame), from the sums.
enum : uint8_t { kCountApiCopies = kSyncKinds, kCountApiEntries, kCountKinds };
struct alignas(64) SyncCells { std::atomic<uint64_t> n[kCountKinds]; };
static SyncCells g_sync_cells[64];
static std::atomic<uint32_t> g_sync_threads;
static void sync_count(unsigned k, uint64_t by = 1) {
    static thread_local const uint32_t cell = (std::min)(g_sync_threads.fetch_add(1, std::memory_order_relaxed), 63u);
    std::atomic<uint64_t>& c = g_sync_cells[cell].n[k];
    if (cell < 63) c.store(c.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);   // (this thread's line only)
    else c.fetch_add(by, std::memory_order_relaxed);
}
static uint64_t sync_total(unsigned k) {
    uint64_t sum = 0;
    for (const SyncCells& c : g_sync_cells) sum += c.n[k].load(std::memory_order_relaxed);
    return sum;
}
static uint64_t g_sync_last[kCountKinds], g_sync_most[kCountKinds];   // (the presenting thread's)
static void descriptor_gate_log(const char* when);
void descriptor_frame() {
    for (unsigned k = 0; k < kCountKinds; ++k) {
        const uint64_t total = sync_total(k), in_frame = total - g_sync_last[k];
        g_sync_last[k] = total;
        if (in_frame > g_sync_most[k]) g_sync_most[k] = in_frame;
    }
    static uint32_t presents;   // (the presenting thread's)
    if (++presents % 600 == 0) descriptor_gate_log("every 600 frames");
}
// A bind resolves an entry in at most this many rounds of waiting for its stripe (F2); then it yields (counted busy).
static constexpr int kBindRounds = 8;
static std::atomic<uint64_t> g_identity_busy;   // 32-byte identities a bind left to a write of the title's in progress
// 32-byte identities whose host copy could not be made with no writer in the way (source or destination outside the host
// heap; a copy onto itself): one attempt per bind each, the entry keeps its host view (S1 of AUDIT-fable-4; before: 8
// rounds, then counted as left to a writer)
static std::atomic<uint64_t> g_identity_failed;

// A constant buffer view the title made in place (its 16 bytes), made on the host at a bind: from its cache when the
// view of these words is the entry's current one, else under the entry's stripe from the words read again there (F2/F3
// of AUDIT-fable-3). The host view is found before the stripe is taken (cbv_view may wait for a pinned region).
static void materialize_native_cbv(DescriptorHeap* heap, uint32_t index) {
    alignas(16) uint32_t seen[4];
    words_now(heap, index, seen);
    if (!native_cbv(seen)) return;
    const CbvWords value = cbv_value(seen);
    if (cbv_cached(heap, index, value)) return;
    if (publication_kind(publication_now(heap, index)) == kWritingTagKind && rule_off(kRuleBindStripe)) {
        g_cbv_busy.fetch_add(1, std::memory_order_relaxed);   // (the order before F2: left at once)
        return;
    }
    D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
    desc.BufferLocation = value.address - D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE;
    desc.SizeInBytes = UINT((value.size - D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT) << 4);
    CbvView v;
    cbv_view(&desc, false, &v);
    for (int round = 0; round < kBindRounds; ++round) {
        BindWrite r;
        {
            EntryLock lock(heap, index);
            BindCheck check(seen, 16);
            alignas(16) uint32_t now[4];
            words_now(heap, index, now);
            const uint32_t own = publication_now(heap, index);
            if (memcmp(now, seen, sizeof now)) return;   // the title stored meanwhile: its words at the next bind
            if (cbv_cached(heap, index, value)) return;  // another bind made it meanwhile
            if (publication_kind(own) == kWritingTagKind) break;   // a title write before its stripe
            r = bind_cbv(heap, index, v, own, nullptr);
        }
        if (r != BindWrite::Busy) {
            ++g_sync_cbv_inline;
            return;
        }
        if (rule_off(kRuleBindStripe)) break;
    }
    g_cbv_busy.fetch_add(1, std::memory_order_relaxed);
}
static void sync_buffer_uav(DescriptorHeap* heap, uint32_t index, const uint32_t* words);
static void sync_copy_sources(DescriptorHeap* heap, uint32_t index, uint32_t count) {
    if (!heap->tag_gen) return;
    for (uint32_t i = index; i < index + count; ++i) {
        const uint32_t* words = tag_words(heap, i);
        if (native_cbv(words)) materialize_native_cbv(heap, i);
        else if (buffer_uav_tag(words)) sync_buffer_uav(heap, i, words);
    }
}
// The source entries' publication words before a host copy (U1 of the 2026-12-03 audit): carry_view_tags reads them again
// after the copy (and after the alias copy) and tags a destination whose source moved meanwhile as an invalid buffer
// UAV: its host view may be the old view, the new one or neither, and no proof may be carried to it. 64 on the stack,
// more in a buffer of the calling thread's that is kept.
struct PublicationsBefore {
    uint32_t local[64];
    const uint32_t* take(const DescriptorHeap* heap, uint32_t index, uint32_t count) {
        if (!heap || !heap->tag_gen || !count) return nullptr;
        uint32_t* out = local;
        if (count > 64) {
            static thread_local std::vector<uint32_t> more;
            if (more.size() < count) more.resize(count);
            out = more.data();
        }
        for (uint32_t i = 0; i < count; ++i) out[i] = publication_now(heap, index + i);
        return out;
    }
};
static std::atomic<uint64_t> g_carry_moved;   // destinations tagged invalid because their source moved during the copy
// XL_DESCRIPTOR_CARRY_UNCHECKED=1 (control of xstest --d16-race and --desc copies only): a copy takes the source's kind as
// read after the host copy, without comparing it with the publication read before (the order before U1).
// XL_TEST_COPY_STALL_US=n (tests only): a copy waits n us between its host copy and its end, so that a fixture's writer
// thread meets that window.
static bool carry_unchecked() {
    static const bool on = [] {
        wchar_t v[4];
        const bool set = GetEnvironmentVariableW(L"XL_DESCRIPTOR_CARRY_UNCHECKED", v, 4) && v[0] == L'1';
        if (set) xl::log("d3d12_xs: XL_DESCRIPTOR_CARRY_UNCHECKED=1 (control only): descriptor copies carry the source's "
                         "kind read after the host copy unchecked");
        return set;
    }();
    return on;
}
static uint32_t copy_stall_us() {
    static const uint32_t us = [] {
        wchar_t v[16];
        return GetEnvironmentVariableW(L"XL_TEST_COPY_STALL_US", v, 16) ? (uint32_t)wcstoul(v, nullptr, 10) : 0u;
    }();
    return us;
}
static thread_local void (*g_after_guest_copy)(void*);
static thread_local void* g_after_guest_copy_context;
extern "C" void XsTestAfterGuestCopy(void (*step)(void*), void* context) {
    g_after_guest_copy = step;
    g_after_guest_copy_context = context;
}
// The end of an API copy (and of descriptor_sync's copies of full-size identities), the write protocol: each
// destination entry's words and publication from its source's, from its begin in `begun` (null: the heap has no words).
// `before`: the source's publication words read before the host copy (null: the source has no words); a source that
// moved meanwhile or was being written leaves its destination invalid (U1). `stale` (descriptor_sync): the title's
// words named an older write of the source, so no proof is carried. `seen` (descriptor_sync, one entry): the title's 32
// bytes the bind read; the words go there only by compare-exchange from them (F1), else the entry ends invalid. False:
// the words of an entry did not stand.
static bool carry_view_tags(DescriptorHeap* source, uint32_t src, DescriptorHeap* dest, uint32_t dst, uint32_t count,
                            const uint32_t* before, const uint32_t* begun, bool stale = false,
                            const uint32_t* seen = nullptr) {
    if (!dest->tag_gen || !begun) return true;
    for (uint32_t at = 0; at < count;) {
        uint32_t n = (std::min)(64u, count - at);
        write_float_bits(dest, dst + at, n, float_view_mask(source, src + at), float_view_mask(source, src + at, Float3DUav),
                         float_view_mask(source, src + at, TypedUint), float_view_mask(source, src + at, TypedFloat),
                         float_view_mask(source, src + at, ExactStore), float_view_mask(source, src + at, Unorm10),
                         float_view_mask(source, src + at, UnormUav), true, float_view_mask(source, src + at, Decoded),
                         float_view_mask(source, src + at, Unorm8), float_view_mask(source, src + at, TitleNull));
        at += n;
    }
    copy_volume_formats(dest->volume_formats, dest->count, dst, source, src, count);
    std::atomic_thread_fence(std::memory_order_acquire);   // (the plane loads stay before the publications read below)
    bool all = true;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t* words = tag_words(source, src + i);
        const uint32_t publication = source->tag_gen ? publication_now(source, src + i) : 0;
        const uint32_t generation = next_generation(begun[i]) & kTagGenerationMask;
        const bool moved = before && before[i] != publication && !carry_unchecked();
        const bool writing = publication_kind(publication) == kWritingTagKind ||
                             (before && publication_kind(before[i]) == kWritingTagKind);
        // Audit S4: the class planes copied above were read from the source after the host copy. A source that moved
        // or was being written proves nothing about the view the destination now holds: every plane unknown (zero),
        // which every class check refuses. (A writer without proof already in flight when `before` was read remains the
        // title-ordering assumption of xs_ring.cpp.)
        if (stale || ((moved || writing) && !carry_unchecked())) write_float_bits(dest, dst + i, 1);
        const bool buffer = buffer_uav_publication(publication) || writing || (before && buffer_uav_publication(before[i])) ||
                            (source->tag_gen && buffer_uav_tag(words));
        uint32_t final = generation;   // kind 0: a view without proof
        alignas(16) uint32_t want[8];
        uint32_t bytes = 16;
        const uint32_t fp = view_fingerprint(dest, dst + i);
        if (source->tag_gen && native_cbv(words)) {   // (made again from its words at the next bind)
            memcpy(want, words, 16);
        } else if (buffer) {
            const bool valid = !moved && !stale && (!writing || carry_unchecked()) &&
                               !descriptor_buffer_uav_invalid(source, src + i);
            if (moved) g_carry_moved.fetch_add(1, std::memory_order_relaxed);
            final |= (valid ? publication_kind(publication) : kInvalidBufferTagKind) << 29;
            buffer_words(dest, dst + i, final, fp, want);
        } else if (!seen && ((source->tag_gen && (words[4] & 0xFFFF0000u) == kTagMagic) || self32_always())) {
            // a texture view's 32-byte identity: the console's API copy writes 32 bytes. A bind's copy (`seen`) writes the
            // 16-byte form only: no bind ever changes bytes 16..31 of an entry (the title may keep data there, F1)
            identity_words(dest, dst + i, final, fp, want);
            bytes = 32;
        } else {
            buffer_words(dest, dst + i, final, fp, want);   // (a source without words of ours: the 16-byte form; tag_self)
        }
        uint32_t* at = tag_words(dest, dst + i);
        bool stood = true;
        if (seen) stood = words_exchange(at, seen, want, bytes, kWordsCopy);
        else memcpy(at, want, bytes);
        if (!stood) {
            final = invalid_after(begun[i]);
            all = false;
        }
        if (buffer) uav_range_carry(source, src + i, publication, dest, dst + i, final);   // (eitaint; before the publication)
        end_write(dest, dst + i, begun[i], final);
    }
    return all;
}
static HRESULT D3DAPI create_pipeline_stream(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid,
                                             void** out) {
    return pipeline_create_stream(desc, iid, out);
}

// The entries a write starting at `index` of `heap` may cover: up to the mirror's end (entries from host_count on live
// there only for heaps larger than the host's), else up to the host heap's end (anything further is counted, never
// written: the host writes past its heap otherwise).
static uint32_t writable(const DescriptorHeap* heap, uint32_t index, uint32_t count) {
    const uint32_t end = heap->mirror && heap->mirror_count > heap->host_count ? heap->mirror_count : heap->host_count;
    return descriptor_span(end, index, count);
}

// sync_buffer_uav's resolution of one guest copy, a bind's write into the entry (under its stripe).
struct GuestCopy {
    uint32_t publication;            // in: the source publication validated before the copy
    uint32_t result = 0;             // out: the destination's publication after it (0: none of ours stands, or lost)
    BufferSync outcome = kSyncCopyFailed;
};
struct CopyOptions {
    GuestCopy* guest = nullptr;
    bool resolve_sources = true;     // the sources' own words first (sync_copy_sources)
    uint32_t expect = ~0u;           // a bind's write (one entry): the destination's word it read (write protocol)
    bool stale = false;              // descriptor_sync: the words named an older write of the source
    bool stripe_held = false;        // the caller holds the destination's stripe
    const uint32_t* seen = nullptr;  // a bind's write: the title's bytes of the destination it read (16 or 32, F1)
    bool* lost = nullptr;            // out (descriptor_sync): the title's bytes changed since (F1)
    bool* yielded = nullptr;         // out (descriptor_sync): not written because a writer began meanwhile (begin or
                                     // write_current failed): only then is another round worth it (S1 of AUDIT-fable-4)
};
// The begun words of a copy's destination entries: 64 on the stack, more in a buffer of the calling thread's.
struct BegunWords {
    uint32_t local[64];
    uint32_t* get(uint32_t count) {
        if (count <= 64) return local;
        static thread_local std::vector<uint32_t> more;
        if (more.size() < count) more.resize(count);
        return more.data();
    }
};
// F5 of AUDIT-fable-3: a guest copy reads its source into a scratch entry of its thread first; only when the source's
// publication is the one validated after that read is the scratch entry copied into the destination, else the
// destination keeps its view (before: the copy went straight in, a moved buffer UAV's was made null and a moved SRV's
// kept whatever it read). One CPU-only host heap of 64 entries, made at the first guest copy and kept for the process (as
// the null-descriptor heaps); threads past the 63rd share the last entry under a lock. Rule scratch off: the order
// before F5.
static std::atomic<uint64_t> g_scratch_kept;   // guest copies whose source moved: the destination kept its view
static std::atomic<uint32_t> g_scratch_threads;
static SRWLOCK g_scratch_shared = SRWLOCK_INIT;
static SIZE_T scratch_first() {
    static const SIZE_T first = [] {
        host::D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.NumDescriptors = 64;
        d.Type = host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        host::ID3D12DescriptorHeap* heap = nullptr;
        if (FAILED(g_host.device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap)))) {
            xl::log("d3d12_xs: the guest copies' scratch heap could not be made: guest copies go straight into their "
                    "destination (the order before F5)");
            return SIZE_T(0);
        }
        counters.mirror_descriptors += d.NumDescriptors;
        return heap->GetCPUDescriptorHandleForHeapStart().ptr;
    }();
    return first;
}
struct ScratchEntry {
    host::D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    bool shared = false;
    ScratchEntry() {
        const SIZE_T first = scratch_first();
        if (!first) return;
        static thread_local const uint32_t cell = (std::min)(g_scratch_threads.fetch_add(1, std::memory_order_relaxed), 63u);
        shared = cell == 63;
        if (shared) AcquireSRWLockExclusive(&g_scratch_shared);
        cpu.ptr = first + SIZE_T(cell) * g_host.increment[0];
    }
    ~ScratchEntry() {
        if (shared) ReleaseSRWLockExclusive(&g_scratch_shared);
    }
    ScratchEntry(const ScratchEntry&) = delete;
    ScratchEntry& operator=(const ScratchEntry&) = delete;
};
// Rule cbv_same (at the declaration of bind_cbv): the entry's side state is what a bind's constant buffer view leaves (no
// class planes, no volume format, no raw alias); anything else means another kind of view was in place and the write is
// made. Under the entry's stripe, before the bind's begin, for an entry whose word is kind 0. An entry a texture slot
// still names (or one being claimed) is not skipped: the full write claims after its begin stands (audit C1); with owner 0
// seen under the stripe the worker cannot write the entry unless a later slot_add, which moves the publication first.
static bool cbv_side_clear(DescriptorHeap* heap, uint32_t index) {
    if (rule_off(kRuleCbvSame) || !heap->tag_gen || index >= (heap->mirror ? heap->mirror_count : heap->host_count) ||
        heap->host_increment != g_host.increment[0])
        return false;
    // Audit C1: never claim here (the bind's begin does not stand yet); a named or busy texture slot takes the full
    // write, which claims after its begin.
    if (heap->texture_of &&
        reinterpret_cast<const std::atomic<uint32_t>*>(&heap->texture_of[index])->load(std::memory_order_acquire) != 0)
        return false;
    for (unsigned plane = 0; plane < ViewPlaneCount; ++plane)
        if (float_view_mask(heap, index, plane) & 1) return false;
    if (static_cast<uint8_t>(volume_formats_at(heap, index))) return false;
    return !heap->alias_failed && (!heap->has_alias_pages() || alias_lookup(heap, index, nullptr) == RawUav::Original);
}
// A constant buffer view a bind makes (under the entry's stripe; `expect`: the word read again under it). `seen`: the
// title's 16 bytes it read, when the view's words go there (a CBV copied in a 32-byte identity); null: they are the
// title's own words already. The view is made once, in the thread's scratch entry (a CPU-only host heap, as the guest
// copies' F5), and its descriptor bytes are compared with the entry's: equal, nothing of the host's is written (rule
// cbv_same); else the scratch entry is copied into the entry (a host descriptor is its bytes: CopyDescriptors is how every
// window and ring copy of ours is made), so the compare costs one 32-byte compare and a copy instead of the view's make.
static BindWrite bind_cbv(DescriptorHeap* heap, uint32_t index, const CbvView& v, uint32_t expect, const uint32_t* seen) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    uint32_t begun = 0;
    RingWriterScope who(kRingBindCbv);
    std::optional<ScratchEntry> scratch;
    bool same = false;
    if (publication_kind(expect) == 0 && cbv_side_clear(heap, index)) {
        scratch.emplace();
        if (scratch->cpu.ptr) {
            XS_PROBE_CALL("bind_cbv: CreateShaderResourceView (raw buffer, into the scratch entry)", v.h, v.d.Format, v.d.ViewDimension, v.d.Buffer.FirstElement | (uint64_t)v.d.Buffer.NumElements << 32, g_host.device->CreateShaderResourceView(v.h, &v.d, scratch->cpu));
            const void* in_place = reinterpret_cast<const void*>((heap->mirror ? heap->mirror_cpu : heap->host_cpu) +
                                                                 SIZE_T(index) * heap->host_increment);
            same = !memcmp(reinterpret_cast<const void*>(scratch->cpu.ptr), in_place, heap->host_increment);
        } else {
            scratch.reset();
        }
    }
    if (same) {
        begun = begin_write(heap, index, expect);   // (the protocol as host_slot begins it; nothing else of host_slot)
        if (!begun) return BindWrite::Busy;
    } else if (!host_slot({SIZE_T(tag_words(heap, index))}, &slot, &written, 1, Begin::Write, expect, &begun)) {
        return written.busy ? BindWrite::Busy : BindWrite::Done;
    }
    if (const uint32_t us = bind_begin_stall_us()) stall_us(us);
    if (!write_current(heap, index, begun)) return BindWrite::Busy;
    if (!same) {
        write_float_bits(heap, index, 1);
        if (scratch) {
            g_host.device->CopyDescriptorsSimple(1, slot, scratch->cpu, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (g_dred_markers) dred::write(slot, v.h, &v.d, v.address);
        } else {
            cbv_write_view(v, slot);
        }
    }
    bool stood = true;
    if (seen) {
        alignas(16) uint32_t want[4];
        memcpy(want, &v.value, sizeof want);
        stood = words_exchange(tag_words(heap, index), seen, want, 16, kWordsCbv);
    }
    const uint32_t final = stood ? next_generation(begun) & kTagGenerationMask : invalid_after(begun);
    if (stood) cbv_cache_put(heap, index, v.value, final);
    end_write(heap, index, begun, final);
    if (same) g_cbv_same.fetch_add(1, std::memory_order_relaxed);
    else fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return stood ? BindWrite::Done : BindWrite::Lost;
}
static std::atomic<uint64_t> g_sync_self_retag;   // descriptor_sync: older identities of an entry itself tagged again (S3)
static bool copy_descriptors_simple_impl(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE source,
                                         D3D12_DESCRIPTOR_HEAP_TYPE type, const CopyOptions& o = {}) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE to, from;
    const host::D3D12_DESCRIPTOR_HEAP_TYPE t = type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED
                                                   ? host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                                   : (host::D3D12_DESCRIPTOR_HEAP_TYPE)type;
    DescriptorHeap* to_heap = heap_of(dest.ptr);
    if (!to_heap) {
        return false;
    }
    DescriptorHeap* from_heap = heap_of(source.ptr);
    if (!from_heap || writable(from_heap, heap_index(from_heap, source.ptr), count) < count) {
        if (count && g_copies_clamped.fetch_add(1, std::memory_order_relaxed) < 4)
            xl::log("d3d12_xs: descriptor copy source range outside heap, %u entries refused", count);
        return false;
    }
    const uint32_t to_index = heap_index(to_heap, dest.ptr), from_index = heap_index(from_heap, source.ptr);
    if (to_heap == from_heap && to_index == from_index) {
        g_copies_onto_themselves.fetch_add(1, std::memory_order_relaxed);   // the bytes stay what they are (uavproof NIT)
        return false;
    }
    const uint32_t n = writable(to_heap, to_index, count);
    if (n < count) {
        g_copies_clamped.fetch_add(1, std::memory_order_relaxed);
        g_descriptors_beyond_host.fetch_add(count - n, std::memory_order_relaxed);
    }
    if (!o.guest && o.resolve_sources) sync_copy_sources(from_heap, from_index, n);
    // The write protocol: the destination's stripes (all at once, ascending), then the texture copy lock; the entries
    // begin under the stripes, so a writer that begins later writes after this copy.
    EntryLocks stripes;
    if (!o.stripe_held && to_heap->tag_gen && n) {
        stripes.add(to_heap, to_index, n);
        stripes.lock();
    }
    TextureCopyLock texture_lock;   // claim, host copy and tracking in one hold (finding 7 of the second audit)
    texture_lock.take(from_heap);
    if (!n || !source_slot(source, &from)) {
        return false;
    }
    PublicationsBefore snapshot;
    const uint32_t* before = o.guest ? nullptr : snapshot.take(from_heap, from_index, n);
    BegunWords begun_words;
    uint32_t* begun = begun_words.get(n);
    // One host copy into the destination's mirror (all of a visible heap's entries are there, finding 12), then into
    // every host window that shows them (fan_out splits at the windows' gaps; counted there).
    Written written;
    RingWriterScope who(o.guest ? kRingBindGuest : o.expect != ~0u ? kRingBindIdentity : t_ring_writer);
    if (!host_slot(dest, &to, &written, n, o.guest ? Begin::Guest : Begin::Write, o.expect, begun)) {
        if (o.guest) o.guest->outcome = written.busy ? kSyncBusy : kSyncCopyFailed;
        if (o.yielded && written.busy) *o.yielded = true;
        return false;
    }
    const bool bind = o.expect != ~0u && to_heap->tag_gen;
    if (bind) {
        if (const uint32_t us = bind_begin_stall_us()) stall_us(us);   // (tests only: XL_TEST_BIND_BEGIN_STALL_US)
        if (!write_current(to_heap, to_index, begun[0])) {   // a title write began meanwhile: it writes after this one
            if (o.guest) o.guest->outcome = kSyncBusy;
            if (o.yielded) *o.yielded = true;
            return false;
        }
    }
    std::optional<ScratchEntry> scratch;
    if (o.guest && !rule_off(kRuleScratch)) {
        scratch.emplace();
        if (!scratch->cpu.ptr) scratch.reset();
    }
    if (scratch) {
        g_host.device->CopyDescriptorsSimple(1, scratch->cpu, from, t);   // (into the destination after the check, F5)
    } else {
        if (o.guest && to_heap->texture_of) texture_slots_claim(to_heap, to_index, 1);
        XS_PROBE_CALL("copy_descriptors_simple: CopyDescriptorsSimple (into the mirror or a CPU heap)", nullptr, n, t, to_index, g_host.device->CopyDescriptorsSimple(n, to, from, t));
        if (g_dred_markers && t == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            dred::copy(n, to, from, g_host.increment[0]);
        }
    }
    if (from_heap->has_alias_pages() || from_heap->alias_failed) alias_copy(to_heap, to_index, from_heap, from_index, n);
    if (t == host::D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        d16s8_dsv_copy(to_heap, to_index, from_heap, from_index, n);   // the stencil-less marks
    }
    if (const uint32_t us = copy_stall_us()) {   // (tests only: XL_TEST_COPY_STALL_US)
        if (o.guest && g_after_guest_copy) {
            const auto step = g_after_guest_copy;
            g_after_guest_copy = nullptr;
            step(g_after_guest_copy_context);
        } else {
            stall_us(us);
        }
    }
    bool keep = false;   // a guest copy whose source moved keeps the destination's view (F5)
    // (after the host copy and the alias copy: what they read is what the words say, or the destination is invalid)
    if (GuestCopy* g = o.guest) {
        // The source's class planes, read BEFORE the publication is read again (audit S4): a writer that changes them
        // after this read moves the publication, so `same` fails and nothing is carried; read after the recheck, a
        // writer between the two could give the destination the old view with the new class.
        uint64_t planes[ViewPlaneCount] = {};
        if (to_heap->tag_gen)
            for (unsigned plane = 0; plane < ViewPlaneCount; ++plane) planes[plane] = float_view_mask(from_heap, from_index, plane);
        const uint8_t format = to_heap->volume_formats ? static_cast<uint8_t>(volume_formats_at(from_heap, from_index)) : 0;
        std::atomic_thread_fence(std::memory_order_acquire);   // (the plane loads stay before the publication's)
        // U1: the source publication validated before the copy, read again. Moved: what was read may be the old view, the
        // new one or neither, and no proof may be carried.
        const bool same = carry_unchecked() || publication_now(from_heap, from_index) == g->publication;
        if (!same) g_carry_moved.fetch_add(1, std::memory_order_relaxed);
        if (scratch) {
            if (same) {
                if (to_heap->texture_of) texture_slots_claim(to_heap, to_index, 1);
                XS_PROBE_CALL("copy_descriptors_simple: CopyDescriptorsSimple (a guest copy from its scratch entry)", nullptr, 1, t, to_index, g_host.device->CopyDescriptorsSimple(1, to, scratch->cpu, t));
                if (g_dred_markers && t == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) dred::copy(1, to, from, g_host.increment[0]);
            } else {
                keep = true;
                g_scratch_kept.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (!same && buffer_uav_publication(g->publication)) {   // (before F5: a UAV's view made null)
            host::D3D12_UNORDERED_ACCESS_VIEW_DESC d;
            null_uav_desc(&d, host::D3D12_UAV_DIMENSION_BUFFER);
            g_host.device->CreateUnorderedAccessView(nullptr, nullptr, &d, to);
            if (g_dred_markers) dred::write(to, nullptr, &d);
        }
        if (to_heap->tag_gen) {
            if (!keep) {
                write_view_plane(to_heap->volume_formats, to_heap->count * 8, to_index * 8, 8, same ? format : 0, 0);
                write_float_bits(to_heap, to_index, 1, same ? planes[Float2DSrv] : 0, same ? planes[Float3DUav] : 0,
                                 same ? planes[TypedUint] : 0, same ? planes[TypedFloat] : 0,
                                 same ? planes[ExactStore] : 0, same ? planes[Unorm10] : 0, same ? planes[UnormUav] : 0, true,
                                 same ? planes[Decoded] : 0, same ? planes[Unorm8] : 0, same ? planes[TitleNull] : 0);
            }
            uint32_t final = (next_generation(begun[0]) & kTagGenerationMask) |
                             ((same ? publication_kind(g->publication) : kInvalidBufferTagKind) << 29);
            alignas(16) uint32_t want[4];
            buffer_words(to_heap, to_index, final, view_fingerprint(to_heap, to_index), want);
            uint32_t* at = tag_words(to_heap, to_index);
            bool stood = true;
            if (o.seen) stood = words_exchange(at, o.seen, want, 16, kWordsGuest);
            else memcpy(at, want, 16);
            if (!stood) final = invalid_after(begun[0]);
            const bool stands = end_write(to_heap, to_index, begun[0], final);
            g->result = stands && stood ? final : 0;
            g->outcome = !stands ? kSyncBusy : !stood ? kSyncLost : same ? kSyncPublished : kSyncMoved;
        }
    } else {
        const bool stood = carry_view_tags(from_heap, from_index, to_heap, to_index, n, before,
                                           to_heap->tag_gen ? begun : nullptr, o.stale, o.seen);
        if (o.lost) *o.lost = !stood;
    }
    if (keep) return true;
    texture_slots_copied(from_heap, from_index, to_heap, to_index, n);
    fan_out(written, n, t);
    return true;
}

static void D3DAPI copy_descriptors_simple(ID3D12Device*, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                           D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        g_target_views_written.fetch_add(1);
    sync_count(kCountApiCopies);
    sync_count(kCountApiEntries, count);
    copy_descriptors_simple_impl(count, dest, source, type);
}

// A refused guest copy (a bind's write under the entry's stripe; `own`: the word it read again there; `seen`: the title's
// 16 bytes it read; null when they only look like an identity of ours: then they are not written at all): the entry keeps
// its host view and is tagged as itself with an invalid publication (its 16 bytes only, by compare-exchange from `seen`:
// F1), so that every proof refuses it (d16 stores, raw aliases) and later binds
// refuse it again from the memo until the title writes it. F4 of AUDIT-fable-3: nothing but the publication (begun from
// `own`) and the ring revisions moves: host_slot cleared the alias kinds and the texture slot of a view that stays, and a
// kept texture-path view then lost its tracking. Its host view is NOT made null (night4fix, the night4 world crash):
// night3fix nulled it, and the title's GPU work through a view the console still had went nowhere.
// XL_TEST_REFUSAL_NULL=1 (control of xstest --desc bytes only): the host view made null, as night3fix did.
static bool refusal_nulls() {
    static const bool on = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_REFUSAL_NULL", v, 4) && v[0] == L'1';
    }();
    return on;
}
struct Refusal {
    uint32_t result;   // the entry's publication after it (0: none stands, or the title's bytes changed: no memo)
    bool busy;         // left to another writer
};
static Refusal refuse_entry(DescriptorHeap* heap, uint32_t index, uint32_t own, const uint32_t* seen) {
    uint32_t begun = 0;
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot{};
    Written written{};
    bool nulled = false;
    if (refusal_nulls()) {
        if (!host_slot({SIZE_T(tag_words(heap, index))}, &slot, &written, 1, Begin::Write, own, &begun)) {
            if (written.busy) return {0, true};
            const uint32_t now = publication_now(heap, index);   // (beyond the host heap: host_slot ended it invalid)
            return {publication_kind(now) == kInvalidBufferTagKind ? now : 0, false};
        }
        write_float_bits(heap, index, 1);
        host::D3D12_UNORDERED_ACCESS_VIEW_DESC d;
        null_uav_desc(&d, host::D3D12_UAV_DIMENSION_BUFFER);
        g_host.device->CreateUnorderedAccessView(nullptr, nullptr, &d, slot);
        if (g_dred_markers) dred::write(slot, nullptr, &d);
        nulled = true;
    } else {
        begun = begin_write(heap, index, own);
        if (!begun) return {0, true};
        if (heap->ring) ring_changed(heap, index, 1, kRingRefusal);
    }
    const uint32_t final = invalid_after(begun);
    alignas(16) uint32_t want[4];
    buffer_words(heap, index, final, view_fingerprint(heap, index), want);
    // (seen null: the bytes are not an identity of ours, only look like one: they stay the title's; the memo refuses them)
    const bool stood = !seen || words_exchange(tag_words(heap, index), seen, want, 16, kWordsRefusal);
    const bool stands = end_write(heap, index, begun, final);
    if (nulled) fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!stands) return {0, true};
    return {stood ? final : 0, false};
}
static void refusal_said(DescriptorHeap* heap, uint32_t index, BufferSync why, uint32_t slot, uint32_t entry,
                         uint32_t publication) {
    static std::atomic<uint32_t> said;
    if (said.fetch_add(1, std::memory_order_relaxed) < 8)
        xl::log("d3d12_xs: buffer view entry %u (heap slot %u) names heap slot %u entry %u generation %u kind %u: %s%s",
                index, unsigned(heap->slot), slot, entry, publication & kTagGenerationMask, publication >> 29,
                kBufferSyncNames[why], why == kSyncSelf ? "" : "; no proof is taken from it");
}

// The words of an older publication of the entry itself (the title stored a copy of its bytes back; in the night4 world
// run the same view, made again since). Under the entry's stripe, from the words read again there: the entry keeps its
// host view, the current publication's, and its 16 bytes are tagged as that publication again (no copy onto itself,
// uavproof NIT; no write of the host view): what it proves is the view in place. When the words' fingerprint names
// another view than the one in place, the entry is refused instead, by name (AUDIT-fable-3 NIT; rule fingerprint off: it
// was assumed to be the same view). night3fix made the view null and the title's GPU work through it went nowhere (the
// night4 world crash); control XL_TEST_REFUSAL_NULL=1. An entry being written (kind 2) is left to its writer, one tagged
// invalid (kind 3) stays so.
static void sync_self_older(DescriptorHeap* heap, uint32_t index, const uint32_t* seen) {
    EntryLock lock(heap, index);
    BindCheck check(seen, 16);
    alignas(16) uint32_t now[4];
    words_now(heap, index, now);
    const uint32_t own = publication_now(heap, index);
    if (memcmp(now, seen, sizeof now) || publication_kind(own) == kInvalidBufferTagKind) return;
    // (N4 of AUDIT-fable-4: a bind that finished while this one waited for the stripe made the words current: nothing left)
    if (buffer_words_name(now, heap->slot, index, own, heap->tag_incarnation, entry_mask(heap))) return;
    if (seen[3] != buffer_uav_check(seen[0], seen[1], seen[2], heap->tag_incarnation)) return;   // (not ours: left alone)
    if (publication_kind(own) == kWritingTagKind) {
        sync_count(kSyncBusy);   // a title write before its stripe
        return;
    }
    const auto slot = uint16_t(seen[0] & kTagSlotMask);
    const uint32_t fp_then = fingerprint_of(heap, seen[1]), fp_now = view_fingerprint(heap, index);
    const bool other = fp_then && fp_now && fp_then != fp_now && !rule_off(kRuleFingerprint);
    if (other || refusal_nulls()) {
        refusal_said(heap, index, other ? kSyncSelfOther : kSyncSelf, slot, index, seen[2]);
        const Refusal r = refuse_entry(heap, index, own, seen);
        sync_count(r.busy ? kSyncBusy : other ? kSyncSelfOther : kSyncSelf);
        return;
    }
    refusal_said(heap, index, kSyncSelf, slot, index, seen[2]);
    alignas(16) uint32_t want[4];
    buffer_words(heap, index, own, fp_now, want);
    // An older identity can retain the current ordinary host view, but its
    // 11-bit fingerprint is not proof of exact identity across publications.
    // In particular do not let a stale native texture copy regain an exact
    // format proof merely because the resolver retags it as current.
    if (publication_kind(own) == 0 &&
        static_cast<uint8_t>(volume_formats_at(heap, index)) >= kR32UintUav)
        write_view_plane(heap->volume_formats, heap->count * 8, index * 8, 8, 0, 0);
    sync_count(words_exchange(tag_words(heap, index), seen, want, 16, kWordsSelf) ? kSyncSelf : kSyncLost);
}
// A guest copy resolved under the registry's lock and the destination's stripe, from the words read again there (F2 of
// AUDIT-fable-3): a bind that met a write in progress waits for the stripe here; when the words are the ones it read and
// no write is in progress it resolves them (again, after a begin that failed: a title write began, kBindRounds rounds);
// when they changed it is done (another bind resolved them: the entry names itself) or yields (the title stored new
// ones); a write still in progress under the stripe is a title write before its stripe: it yields. Yields are counted.
static void resolve_guest(DescriptorHeap* heap, uint32_t index, const uint32_t* seen) {
    const uint32_t magic = seen[0], publication = seen[2], check = seen[3];
    const auto slot = uint16_t(magic & kTagSlotMask);
    for (int round = 0;; ++round) {
        auto* source = lock_descriptor_source(slot);
        bool again = false;
        unsigned outcome = kSyncKinds;   // (none: done by another bind)
        {
            EntryLock lock(heap, index);
            BindCheck bind_check(seen, 16);
            alignas(16) uint32_t now[4];
            words_now(heap, index, now);
            const uint32_t own = publication_now(heap, index);
            if (memcmp(now, seen, sizeof now)) {
                if (!buffer_words_name(now, heap->slot, index, own, heap->tag_incarnation, entry_mask(heap)))
                    outcome = kSyncBusy;
            } else if (publication_kind(own) == kWritingTagKind && !rule_off(kRuleWritingSkip)) {
                outcome = kSyncBusy;
            } else if (memo_matches(heap, index, seen, own)) {
                outcome = publication_kind(own) == kInvalidBufferTagKind ? kSyncRefusedMemo : kSyncReused;
            } else {
                // (kind 0: a buffer SRV's 16-byte identity, copied without proof; 4..7: a buffer UAV's)
                const uint32_t entry = source && source->tag_gen ? seen[1] & entry_mask(source) : ~0u;
                const bool valid = source && source->tag_gen && entry < source->count &&
                                   publication_now(source, entry) == publication &&
                                   (buffer_uav_publication(publication) || publication_kind(publication) == 0) &&
                                   (publication & kTagGenerationMask) != kTagGenerationMask &&
                                   check == buffer_uav_check(magic, seen[1], publication, source->tag_incarnation);
                GuestCopy g{publication};
                if (valid) {
                    // U1: the publication validated here is compared after the host copy; the write yields to the title's.
                    CopyOptions o;
                    o.guest = &g;
                    o.expect = own;
                    o.stripe_held = true;
                    o.seen = seen;
                    copy_descriptors_simple_impl(1, {SIZE_T(tag_words(heap, index))}, {SIZE_T(tag_words(source, entry))},
                                                 D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, o);
                    if (g.outcome == kSyncPublished) {
                        framedump_copied(SIZE_T(tag_words(heap, index)), SIZE_T(tag_words(source, entry)));
                        ++g_sync_copied;
                    } else if (g.outcome == kSyncMoved) {
                        refusal_said(heap, index, kSyncMoved, slot, entry, publication);
                    }
                }
                if (!valid || g.outcome == kSyncCopyFailed) {
                    g.outcome = valid ? kSyncCopyFailed : kSyncUnavailable;
                    refusal_said(heap, index, g.outcome, slot, seen[1], publication);
                    // Words with our tag whose check does not hold for a live heap are no identity of ours (title data
                    // that looks like one, or a heap gone): refused by the publication and the memo, the bytes untouched.
                    const bool ours = source && source->tag_gen &&
                                      check == buffer_uav_check(magic, seen[1], publication, source->tag_incarnation);
                    const Refusal r = refuse_entry(heap, index, own, ours ? seen : nullptr);
                    g.result = r.result;
                    if (r.busy) g.outcome = kSyncBusy;
                    else if (!r.result) g.outcome = kSyncLost;
                }
                if (g.outcome == kSyncBusy && round + 1 < kBindRounds && !rule_off(kRuleBindStripe)) again = true;
                else outcome = g.outcome;
                if (g.result) memo_record(heap, index, seen, g.result);   // a resolution, or a refusal (kind 3: refused again)
            }
        }
        unlock_descriptor_source();
        if (!again) {
            if (outcome != kSyncKinds) sync_count(outcome);
            return;
        }
    }
}
static void sync_buffer_uav(DescriptorHeap* heap, uint32_t index, const uint32_t*) {
    alignas(16) uint32_t seen[4];
    words_now(heap, index, seen);   // one read of the title's words
    const uint32_t own = publication_now(heap, index);
    if (uint16_t(seen[0] & kTagSlotMask) == heap->slot && (seen[1] & entry_mask(heap)) == index) {
        if (buffer_words_name(seen, heap->slot, index, own, heap->tag_incarnation, entry_mask(heap))) return;   // itself
        if (publication_kind(own) == kInvalidBufferTagKind) return;   // (an entry tagged invalid stays so)
        if (publication_kind(own) == kWritingTagKind && rule_off(kRuleBindStripe)) return;   // (before F2: left to its writer)
        sync_self_older(heap, index, seen);
        return;
    }
    if (publication_kind(own) == kWritingTagKind) {
        // the title or another bind is writing the entry: wait for its stripe and read again (F2); before F2 the bind
        // went on at once (rule bind_stripe off), and with rule writing_skip off it resolved the entry being written
        if (rule_off(kRuleBindStripe) && !rule_off(kRuleWritingSkip)) {
            sync_count(kSyncBusy);
            return;
        }
    } else if (memo_matches(heap, index, seen, own)) {
        // Resolved (or refused) from exactly these words, not written since: the host view is that resolution's.
        sync_count(publication_kind(own) == kInvalidBufferTagKind ? kSyncRefusedMemo : kSyncReused);
        return;
    }
    resolve_guest(heap, index, seen);
}

// XL_TEST_SELF_RETAG=0 (control of xstest --desc self only): an older identity of an entry itself is copied onto the entry
// at every bind (nothing is copied, nothing tagged), as before night4fix.
static bool self_retag() {
    static const bool on = [] {
        wchar_t v[4];
        return !(GetEnvironmentVariableW(L"XL_TEST_SELF_RETAG", v, 4) && v[0] == L'0');
    }();
    return on;
}
static std::atomic<uint64_t> g_sync_self_other;   // 32-byte identities of an entry itself that named another view
static inline void identity_now(const DescriptorHeap* heap, uint32_t i, uint32_t* out) {
    const __m128i* at = reinterpret_cast<const __m128i*>(tag_words(heap, i));
    _mm_store_si128(reinterpret_cast<__m128i*>(out), _mm_load_si128(at));
    _mm_store_si128(reinterpret_cast<__m128i*>(out + 4), _mm_load_si128(at + 1));
}
// S3 of the night4fix re-audit: the identity of an older write of this entry itself (the title stored a copy of it back).
// The entry keeps its current host view and only the words are tagged again, once: under the entry's stripe from the
// words read again there, begun from the word read there (a bind's write, F3), in the 16-byte form (bytes 0..15 by
// compare-exchange, F1; bytes 16..31 stay as the title left them; later binds find the 16-byte words current). When the fingerprint names another view than the one in place, the entry is tagged invalid
// instead (counted). An entry tagged invalid stays so.
static void sync_retag(DescriptorHeap* heap, uint32_t i, const uint32_t* seen) {
    EntryLock lock(heap, i);
    BindCheck check(seen, 32);
    alignas(16) uint32_t now[8];
    identity_now(heap, i, now);
    const uint32_t own = publication_now(heap, i);
    if (memcmp(now, seen, sizeof now) || publication_kind(own) == kInvalidBufferTagKind) return;
    if (publication_kind(own) == kWritingTagKind) {
        g_identity_busy.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t fp_then = fingerprint_of(heap, seen[5]), fp_now = view_fingerprint(heap, i);
    const bool other = fp_then && fp_now && fp_then != fp_now && !rule_off(kRuleFingerprint);
    const uint32_t begun = begin_write(heap, i, own);
    if (!begun) {
        if (!bind_words_moved(heap, i)) g_identity_busy.fetch_add(1, std::memory_order_relaxed);   // (else the title's)
        return;
    }
    uint32_t final = other ? invalid_after(begun) : next_generation(begun) & kTagGenerationMask;
    alignas(16) uint32_t want[4];
    buffer_words(heap, i, final, fp_now, want);   // (the 16-byte form: a bind never changes bytes 16..31)
    if (!words_exchange(tag_words(heap, i), seen, want, 16, kWordsRetag)) final = invalid_after(begun);
    write_float_bits(heap, i, 1);
    end_write(heap, i, begun, final);
    if (other) {
        g_sync_self_other.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_sync_self_retag.fetch_add(1, std::memory_order_relaxed);
        g_sync_stale.fetch_add(1, std::memory_order_relaxed);
    }
}
// An entry holding a 32-byte identity that names another entry: the source's view copied into it under its stripe, or a
// constant buffer view the title made in place in the source made here (F2/F3: from the words read again under the
// stripe, kBindRounds rounds after a failed begin).
static void sync_identity(DescriptorHeap* heap, uint32_t i, const uint32_t* seen) {
    const uint32_t magic = seen[4], w5 = seen[5], gen = seen[6];
    const D3D12_CPU_DESCRIPTOR_HANDLE dest{(SIZE_T)(uintptr_t)tag_words(heap, i)};
    for (int round = 0;; ++round) {
        // The source heap under the registry's lock (uavproof NIT: it was read unlocked, and a heap destroyed meanwhile was
        // copied from); its own words resolved first, then the copy under this entry's stripe.
        DescriptorHeap* source = lock_descriptor_source((uint16_t)(magic & 0xFFFF));
        const uint32_t from = source && source->tag_gen ? w5 & entry_mask(source) : ~0u;
        if (!source || !source->tag_gen || from >= source->count) {
            unlock_descriptor_source();
            g_sync_gone.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const uint32_t* sw = tag_words(source, from);
        if (native_cbv(sw)) {
            // A constant buffer view the title made in place in the source: made here from the source's words, its host view
            // found after the registry's lock is released (night4fix NIT: cbv_view may wait up to 3 s for a pinned region,
            // and the lock held across it stalled every heap's creation and destruction). This entry's 16 bytes become the
            // view's (by compare-exchange, F1), so its later binds find it current.
            const CbvWords value = cbv_value(sw);
            const bool stale = publication_now(source, from) != gen;
            unlock_descriptor_source();
            if (stale) g_sync_stale.fetch_add(1, std::memory_order_relaxed);
            D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
            desc.BufferLocation = value.address - D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE;
            desc.SizeInBytes = UINT((value.size - D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT) << 4);
            CbvView v;
            cbv_view(&desc, false, &v);
            for (int r = round; r < kBindRounds; ++r) {
                BindWrite w;
                {
                    EntryLock lock(heap, i);
                    BindCheck check(seen, 32);
                    alignas(16) uint32_t now[8];
                    identity_now(heap, i, now);
                    const uint32_t own = publication_now(heap, i);
                    if (memcmp(now, seen, sizeof now)) return;   // (made by another bind, or the title stored meanwhile)
                    if (publication_kind(own) == kWritingTagKind) break;
                    w = bind_cbv(heap, i, v, own, seen);
                }
                if (w != BindWrite::Busy) {
                    ++g_sync_cbv_inline;
                    g_sync_copied.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (rule_off(kRuleBindStripe)) break;
            }
            g_cbv_busy.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (buffer_uav_tag(sw)) sync_buffer_uav(source, from, sw);
        const bool stale = publication_now(source, from) != gen;
        bool copied = false, busy = false, lost = false, yielded = false;
        {
            EntryLock lock(heap, i);
            BindCheck check(seen, 32);
            // (night4fix NIT: under the stripe, the entry is still what was read; else the title wrote it meanwhile)
            alignas(16) uint32_t now[8];
            identity_now(heap, i, now);
            const uint32_t own = publication_now(heap, i);
            if (memcmp(now, seen, sizeof now)) {
                // copied by another bind (its stripe was released: its write is complete), or the title stored meanwhile
                // (its words at the next bind): nothing left to this bind
            } else if (publication_kind(own) == kWritingTagKind && !rule_off(kRuleWritingSkip)) {
                busy = true;
            } else {
                CopyOptions o;
                o.resolve_sources = false;
                o.expect = own;
                o.stale = stale;
                o.stripe_held = true;
                o.seen = seen;
                o.lost = &lost;
                o.yielded = &yielded;
                copied = copy_descriptors_simple_impl(1, dest, {SIZE_T(tag_words(source, from))},
                                                      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, o);   // (tags the entry)
                if (copied && stale) write_float_bits(heap, i, 1);
                // S1 of AUDIT-fable-4: another round only when the copy yielded to a writer; a copy that cannot be made
                // (source or destination outside the host heap) fails the same way every round: one attempt, by name
                busy = !copied && (yielded || rule_off(kRuleIdentityOnce));
                if (!copied && !yielded) g_identity_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (copied) framedump_copied(dest.ptr, (uint64_t)(uintptr_t)tag_words(source, from));   // (XL_FRAME_DUMP's record)
        unlock_descriptor_source();
        if (copied) {
            g_sync_copied.fetch_add(1, std::memory_order_relaxed);
            if (stale) g_sync_stale.fetch_add(1, std::memory_order_relaxed);   // the source was written again since the title copied it
            return;
        }
        if (!busy) return;
        if (round + 1 >= kBindRounds || rule_off(kRuleBindStripe)) {
            g_identity_busy.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}
void descriptor_sync(DescriptorHeap* heap, uint32_t index, uint32_t span) {
    if (!heap->tag_gen) {
        return;
    }
    if (span == ~0u || span == 0) {
        g_sync_unbounded.fetch_add(1, std::memory_order_relaxed);   // unbounded or unknown length: not looked at (counted)
        return;
    }
    if (span > 4096) {
        span = 4096;
        g_sync_cut.fetch_add(1, std::memory_order_relaxed);
    }
    const uint64_t t0 = __rdtsc();
    const uint32_t end = index + span < heap->count ? index + span : heap->count;
    const uint32_t self_magic = kTagMagic | heap->slot, mask = entry_mask(heap);
    for (uint32_t i = index; i < end; i++) {
        const uint32_t* w = tag_words(heap, i);
        if (native_cbv(w)) {
            materialize_native_cbv(heap, i);
            continue;
        }
        if (buffer_uav_tag(w)) {
            sync_buffer_uav(heap, i, w);
            continue;
        }
        alignas(16) uint32_t seen[8];
        identity_now(heap, i, seen);
        const uint32_t w0 = seen[0], magic = seen[4], w5 = seen[5], gen = seen[6], check = seen[7];
        const uint32_t own = publication_now(heap, i);
        if (magic == self_magic && (w5 & mask) == i && gen == own && w0 == ~check)
            continue;
        if ((magic & 0xFFFF0000u) != kTagMagic || check != self_check(magic, w5, gen) || w0 != ~check) {
            if (w0 && !(seen[1] | seen[2] | seen[3])) {
                // Words 0..3 of a full-size identity ({~check, 0, 0, 0}) over other words 4..7: the title copied 16 bytes,
                // the native size of a BUFFER view, from a view that carries its identity in 32 (a buffer SRV: uavproof
                // NIT). The source cannot be named from these words; the entry keeps its host view (counted, said).
                if (g_sync_half_copies.fetch_add(1, std::memory_order_relaxed) < 4)
                    xl::log("d3d12_xs: descriptor entry %u of heap slot %u holds a 16-byte copy of a 32-byte identity (a "
                            "buffer SRV copied at its native size?): %08x 0 0 0 | %08x %08x %08x %08x; left as it is",
                            i, unsigned(heap->slot), w0, magic, w5, gen, check);
            } else if (w0 | seen[1] | seen[2] | seen[3] | magic | w5 | gen | check) {
                if (g_sync_unknown.fetch_add(1, std::memory_order_relaxed) < 6) {   // words of neither kind: left as they are
                    xl::log("d3d12_xs: descriptor words of neither kind at heap %p entry %u: %08x %08x %08x %08x %08x %08x %08x %08x",
                            heap->shadow, i, w0, seen[1], seen[2], seen[3], magic, w5, gen, check);
                }
            }
            continue;   // (all zero: never written; the host entry is the heap's null view)
        }
        if (publication_kind(own) == kWritingTagKind && rule_off(kRuleBindStripe) && !rule_off(kRuleWritingSkip))
            continue;   // (before F2: being written, left to its writer at once; now the stripe is waited for below)
        if (magic == self_magic && (w5 & mask) == i && self_retag()) {
            sync_retag(heap, i, seen);
            continue;
        }
        sync_identity(heap, i, seen);
    }
    g_sync_checked.fetch_add(end > index ? end - index : 0, std::memory_order_relaxed);
    g_sync_binds.fetch_add(1, std::memory_order_relaxed);
    g_sync_ticks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
    if (end - index > g_sync_widest.load(std::memory_order_relaxed)) {
        g_sync_widest.store(end - index, std::memory_order_relaxed);
    }
}
// The world gate's line (AUDIT-fable-3): what must stay 0 or near it in a world run, every 600 frames and at exit.
static void descriptor_gate_log(const char* when) {
    const double frames = (double)(counters.frames.load() ? counters.frames.load() : 1);
    char lost[400];
    size_t n = 0;
    lost[0] = 0;
    for (unsigned k = 0; k < kWordsSites; ++k)
        n += _snprintf_s(lost + n, sizeof lost - n, _TRUNCATE, "%s%s %llu", k ? ", " : "", kWordsSiteNames[k],
                         (unsigned long long)g_words_lost[k].load());
    xl::log("d3d12_xs descriptor world gate (%s): buffer_sync_busy %llu, CBVs a bind left %llu, identities a bind left "
            "%llu, identity copies that could not be made (no writer in the way; one attempt each) %llu; API descriptor "
            "copies %llu calls / %llu entries (%.2f / %.2f per frame, at most %llu / %llu in one frame); title bytes "
            "changed during a bind's write (compare-exchange lost) by site: %s; writes without proof made again under the stripe %llu; guest copies whose source moved (view kept) %llu",
            when, (unsigned long long)sync_total(kSyncBusy), (unsigned long long)g_cbv_busy.load(),
            (unsigned long long)g_identity_busy.load(), (unsigned long long)g_identity_failed.load(),
            (unsigned long long)sync_total(kCountApiCopies),
            (unsigned long long)sync_total(kCountApiEntries), sync_total(kCountApiCopies) / frames,
            sync_total(kCountApiEntries) / frames, (unsigned long long)g_sync_most[kCountApiCopies],
            (unsigned long long)g_sync_most[kCountApiEntries], lost, (unsigned long long)g_plain_redone.load(),
            (unsigned long long)g_scratch_kept.load());
}
void descriptor_tags_log() {
    const double frames = (double)(counters.frames.load() ? counters.frames.load() : 1);
    xl::log("d3d12_xs descriptors the title copies itself: per frame %.1f table binds looked at, %.1f entries, %.2f host "
            "copies, %.2f us in all (host copies included); widest table %u entries", g_sync_binds.load() / frames,
            g_sync_checked.load() / frames, g_sync_copied.load() / frames,
            tsc_ms(g_sync_ticks.load()) * 1000.0 / frames, g_sync_widest.load());
    xl::log("d3d12_xs descriptors the title copies itself: entries looked at in bound tables %llu, host copies made %llu (of "
            "them from a source written again since %llu), constant buffer views the title made in place %llu, words of "
            "neither kind %llu, sources gone %llu; tables not looked at: unbounded or unknown length %llu, cut at 4096 entries %llu",
            g_sync_checked.load(), g_sync_copied.load(), g_sync_stale.load(), g_sync_cbv_inline.load(), g_sync_unknown.load(),
            g_sync_gone.load(), g_sync_unbounded.load(), g_sync_cut.load());
    xl::log("d3d12_xs descriptors the title copies itself: words of neither kind that are 16-byte copies of a 32-byte "
            "identity (buffer SRVs copied at their native size) %llu; API copies of an entry onto itself %llu",
            g_sync_half_copies.load(), g_copies_onto_themselves.load());
    // The world run's numbers (2026-12-03 audit U3): guest copies of buffer UAVs at binds, per outcome.
    for (unsigned k = 0; k < kSyncKinds; ++k) {
        const uint64_t total = sync_total(k);
        xl::log("d3d12_xs buffer UAV guest copies %s: %llu (%.3f per frame, at most %llu in one frame)", kBufferSyncNames[k],
                total, total / frames, g_sync_most[k]);
    }
    uint64_t refused = sync_total(kSyncSelfOther);
    for (unsigned k = kSyncUnavailable; k <= kSyncCopyFailed; ++k) refused += k == kSyncSelf ? 0 : sync_total(k);
    xl::log("d3d12_xs buffer UAV identities: %llu guest copies published, %llu reused, %llu refused (%.3f per frame), %llu "
            "refused again from the memo, %llu left to a title write in progress; destinations tagged invalid because the "
            "source moved during a copy %llu; memo pages %llu (%llu KiB); descriptor write counts saturated %llu",
            sync_total(kSyncPublished), sync_total(kSyncReused), refused, refused / frames, sync_total(kSyncRefusedMemo),
            sync_total(kSyncBusy), g_carry_moved.load(), g_memo_pages.load(),
            g_memo_pages.load() * sizeof(BufferMemoPage) / 1024, g_generation_saturated.load());
    xl::log("d3d12_xs descriptor writes (the write protocol): ends that did not stand because another writer began %llu, "
            "writes left to a later writer under the stripe %llu, constant buffer views a bind left to another writer %llu; "
            "older identities of an entry itself tagged again %llu, refused because they named another view %llu",
            g_write_conflicts.load(), g_write_skipped.load(), g_cbv_busy.load(), g_sync_self_retag.load(),
            g_sync_self_other.load());
    xl::log("d3d12_xs constant buffer views at binds (rule cbv_same): %llu resolved after a miss of the view cache, of them "
            "%llu found in place (the same host view again: nothing written, no ring revision; %.2f per frame)",
            g_sync_cbv_inline.load(), g_cbv_same.load(), g_cbv_same.load() / frames);
    descriptor_gate_log("at exit");
}
// xstest --d16-race: the host descriptor bytes of a title's CBV/SRV/UAV entry (the mirror's, or the host heap's), to
// compare a resolved copy with reference views. Returns the bytes copied (0: no such entry).
static const uint8_t* host_descriptor(SIZE_T title_handle, DescriptorHeap** heap_out, uint32_t* index_out) {
    DescriptorHeap* heap = heap_of(title_handle);
    if (!heap || heap->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return nullptr;
    const uint32_t index = heap_index(heap, title_handle);
    if (index >= (heap->mirror ? heap->mirror_count : heap->host_count)) return nullptr;
    if (heap_out) *heap_out = heap;
    if (index_out) *index_out = index;
    return (const uint8_t*)((heap->mirror ? heap->mirror_cpu : heap->host_cpu) + (SIZE_T)index * heap->host_increment);
}
extern "C" uint32_t XsTestHostDescriptor(SIZE_T title_handle, void* out, uint32_t bytes) {
    DescriptorHeap* heap = nullptr;
    const uint8_t* at = host_descriptor(title_handle, &heap, nullptr);
    if (!at || !out) return 0;
    const uint32_t n = bytes < heap->host_increment ? bytes : heap->host_increment;
    memcpy(out, at, n);
    return n;
}
// xmem_vram_test --raw-target (srvfix): the channel class the module records for an entry now, as typed_views_ok reads
// it: bit 0 the float class (TypedFloat), bit 1 the unsigned integer class (TypedUint); 0 or 3: no proven class.
extern "C" uint32_t XsTestViewClass(SIZE_T title_handle) {
    DescriptorHeap* heap = heap_of(title_handle);
    if (!heap) return 0;
    const uint32_t index = heap_index(heap, title_handle);
    return uint32_t(float_view_mask(heap, index, TypedFloat) & 1) | uint32_t(float_view_mask(heap, index, TypedUint) & 1) << 1;
}
// xstest --desc: the d16 bits the module would prove for an entry now (descriptor_d16_uint_bits).
extern "C" uint32_t XsTestDescriptorD16Bits(SIZE_T title_handle) {
    DescriptorHeap* heap = heap_of(title_handle);
    return heap ? descriptor_d16_uint_bits(heap, heap_index(heap, title_handle)) : 0;
}
// xstest --desc stripes: the host descriptor bytes of an entry and the d16 bits proven for them, from one publication:
// the publication is read before and after the bytes (writers move it before the host view); ~0u when it moved.
extern "C" uint32_t XsTestD16Snapshot(SIZE_T title_handle, void* out, uint32_t bytes) {
    DescriptorHeap* heap = nullptr;
    uint32_t index = 0;
    const uint8_t* at = host_descriptor(title_handle, &heap, &index);
    if (!at || !out || !heap->tag_gen) return ~0u;
    const uint32_t before = publication_now(heap, index);
    const uint32_t bits = descriptor_d16_uint_bits(heap, index);
    memcpy(out, at, bytes < heap->host_increment ? bytes : heap->host_increment);
    _ReadWriteBarrier();
    return publication_now(heap, index) == before ? bits : ~0u;
}
// xstest --raw-outputs case 10: an entry's raw alias (its kind; the alias's host descriptor bytes when it has one).
extern "C" int XsTestAliasDescriptor(SIZE_T title_handle, void* out, uint32_t bytes) {
    DescriptorHeap* heap = nullptr;
    uint32_t index = 0;
    if (!host_descriptor(title_handle, &heap, &index)) return -1;
    host::D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    const RawUav kind = alias_lookup(heap, index, &cpu);
    if (kind == RawUav::Alias && out && cpu.ptr) memcpy(out, (const void*)cpu.ptr, bytes < heap->host_increment ? bytes : heap->host_increment);
    return int(kind);
}
uint64_t descriptor_test_counter(const char* name) {   // xstest (XsTestCounter): ~0 when not one of these
    static const char* const names[kSyncKinds] = {"buffer_sync_published", "buffer_sync_reused", "buffer_sync_refused_memo",
                                                  "buffer_sync_unavailable", "buffer_sync_self", "buffer_sync_moved",
                                                  "buffer_sync_copy_failed", "buffer_sync_busy", "buffer_sync_lost",
                                                  "buffer_sync_self_other"};
    for (unsigned k = 0; k < kSyncKinds; ++k)
        if (!strcmp(name, names[k])) return sync_total(k);
    if (!strcmp(name, "buffer_carry_moved")) return g_carry_moved.load();
    if (!strcmp(name, "sync_half_copies")) return g_sync_half_copies.load();
    if (!strcmp(name, "sync_self_retag")) return g_sync_self_retag.load();
    if (!strcmp(name, "copies_onto_themselves")) return g_copies_onto_themselves.load();
    if (!strcmp(name, "sync_copied")) return g_sync_copied.load();
    if (!strcmp(name, "sync_stale")) return g_sync_stale.load();
    if (!strcmp(name, "write_conflicts")) return g_write_conflicts.load();
    if (!strcmp(name, "write_skipped")) return g_write_skipped.load();
    if (!strcmp(name, "cbv_busy")) return g_cbv_busy.load();
    if (!strcmp(name, "cbv_same")) return g_cbv_same.load();
    if (!strcmp(name, "sync_cbv_inline")) return g_sync_cbv_inline.load();
    if (!strcmp(name, "identity_busy")) return g_identity_busy.load();
    if (!strcmp(name, "identity_failed")) return g_identity_failed.load();
    if (!strcmp(name, "plain_redone")) return g_plain_redone.load();
    if (!strcmp(name, "scratch_kept")) return g_scratch_kept.load();
    if (!strcmp(name, "sync_self_other")) return g_sync_self_other.load();
    if (!strcmp(name, "api_copies")) return sync_total(kCountApiCopies);
    if (!strcmp(name, "words_lost")) {
        uint64_t sum = 0;
        for (const auto& c : g_words_lost) sum += c.load();
        return sum;
    }
    return ~0ull;
}

// ---------------------------------------------------------------------------------------------------------------
// Immediate samplers share a volatile table window over immutable descriptors.
// A pipeline publishes only slots its shaders can read. Unused registers in
// overlapping windows may acquire a state later without changing any prior use.
static SRWLOCK g_imm_lock = SRWLOCK_INIT;
static ImmediateSlots g_imm_slots;
static std::array<host::D3D12_SAMPLER_DESC, kImmediateHeapEntries> g_imm_states;
static uint16_t g_imm_state_count;
static std::vector<DescriptorHeap*>* g_imm_heaps;
static uint64_t g_imm_requests, g_imm_full, g_imm_reused, g_imm_ticks;
static uint32_t g_imm_default_heaps;

uint32_t immediate_heap_entries() { return kImmediateHeapEntries; }

static void imm_write(DescriptorHeap* heap, uint32_t slot, uint16_t state) {
    g_host_samplers.fetch_add(1, std::memory_order_relaxed);
    g_host.device->CreateSampler(&g_imm_states[state - 1],
        {heap->host_cpu + (SIZE_T)(heap->immediate_first + slot) * heap->host_increment});
}

uint16_t immediate_block(const ImmediateSampler* samplers, uint32_t count) {
    std::array<host::D3D12_SAMPLER_DESC, kImmediateTableSamplers> descs;
    for (uint32_t i = 0; i < count; ++i)
        xsb::sampler_from_words(samplers[i].words, samplers[i].compare, &descs[i]);

    const uint64_t start = __rdtsc();
    AcquireSRWLockExclusive(&g_imm_lock);
    ImmediateSlots::Table table{};
    const uint16_t before = g_imm_state_count;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t state = 0;
        while (state < g_imm_state_count && memcmp(&g_imm_states[state], &descs[i], sizeof descs[i]))
            ++state;
        if (state == g_imm_state_count) {
            if (state == g_imm_states.size()) break;
            g_imm_states[g_imm_state_count++] = descs[i];
        }
        table[samplers[i].reg] = state + 1;
    }

    const uint32_t used = g_imm_slots.used;
    bool complete = true;
    for (uint32_t i = 0; i < count; ++i) complete &= table[samplers[i].reg] != 0;
    const uint16_t base = complete ? g_imm_slots.intern(table, [](uint32_t slot, uint16_t state) {
        if (g_imm_heaps) for (DescriptorHeap* heap : *g_imm_heaps) imm_write(heap, slot, state);
    }) : 0;
    ++g_imm_requests;
    if (!base) {
        g_imm_state_count = before;
        ++g_imm_full;
    } else if (g_imm_slots.used == used) {
        ++g_imm_reused;
    }
    g_imm_ticks += __rdtsc() - start;
    ReleaseSRWLockExclusive(&g_imm_lock);
    return base;
}

void immediate_heap(DescriptorHeap* heap, bool add) {
    AcquireSRWLockExclusive(&g_imm_lock);
    if (!g_imm_heaps) g_imm_heaps = new std::vector<DescriptorHeap*>;
    if (add) {
        g_imm_heaps->push_back(heap);
        g_imm_default_heaps += heap->count == 0;
        for (uint32_t slot = 0; slot < g_imm_slots.high; ++slot)
            if (const uint16_t state = g_imm_slots.states[slot]) imm_write(heap, slot, state);
    } else {
        g_imm_heaps->erase(std::remove(g_imm_heaps->begin(), g_imm_heaps->end(), heap), g_imm_heaps->end());
    }
    ReleaseSRWLockExclusive(&g_imm_lock);
}

void immediate_log() {
    AcquireSRWLockShared(&g_imm_lock);
    const auto used = g_imm_slots.used, high = g_imm_slots.high;
    const auto states = g_imm_state_count;
    const auto fallback = g_imm_default_heaps;
    const size_t heaps = g_imm_heaps ? g_imm_heaps->size() : 0;
    const uint64_t requests = g_imm_requests, full = g_imm_full, reused = g_imm_reused, ticks = g_imm_ticks;
    ReleaseSRWLockShared(&g_imm_lock);
    xl::log("d3d12_xs immediate samplers: %u/%u slots written (high water %u), %u states in %zu visible heaps (%u fallback); "
            "%llu requests, %llu reused without writes, %llu exhausted, %.2f us/request",
            used, kImmediateHeapEntries, high, states, heaps, fallback,
            requests, reused, full, requests ? tsc_ms(ticks) * 1000.0 / requests : 0.0);
}

// The texture path's side of a copy with ranges (xs_texture.cpp): source and destination ranges walked together;
// before the copy every destination slot is claimed, after it the textures carried are tracked in their new slots.
static void texture_copy_runs(UINT dest_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dests, const UINT* dest_sizes,
                              UINT source_count, const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* source_sizes,
                              bool after) {
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < dest_count && si < source_count) {
        const UINT dn = dest_sizes ? dest_sizes[di] : 1, sn = source_sizes ? source_sizes[si] : 1;
        if (doff >= dn) {
            di++;
            doff = 0;
            continue;
        }
        if (soff >= sn) {
            si++;
            soff = 0;
            continue;
        }
        const UINT n = dn - doff < sn - soff ? dn - doff : sn - soff;
        DescriptorHeap* to = heap_of(dests[di].ptr);
        DescriptorHeap* from = heap_of(sources[si].ptr);
        if (to) {
            const uint32_t to_index = heap_index(to, dests[di].ptr) + doff;
            if (!after) {
                texture_slots_claim(to, to_index, n);
            } else if (from) {
                texture_slots_copied(from, heap_index(from, sources[si].ptr) + soff, to, to_index, n);
            }
        }
        doff += n;
        soff += n;
    }
}

// Pairs the destination and source ranges of a CopyDescriptors call into runs that are contiguous on both sides (`di`,
// `si`: the ranges' indices).
template <class F>
static void copy_runs(UINT dest_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dests, const UINT* dest_sizes,
                      UINT source_count, const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* source_sizes, F&& fn) {
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < dest_count && si < source_count) {
        const UINT dn = dest_sizes ? dest_sizes[di] : 1, sn = source_sizes ? source_sizes[si] : 1;
        if (doff >= dn) {
            di++;
            doff = 0;
            continue;
        }
        if (soff >= sn) {
            si++;
            soff = 0;
            continue;
        }
        const UINT run = dn - doff < sn - soff ? dn - doff : sn - soff;
        fn(run, dests[di], doff, sources[si], soff, di, si);
        doff += run;
        soff += run;
    }
}
static void D3DAPI copy_descriptors(ID3D12Device* device, UINT dest_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dests,
                                    const UINT* dest_sizes, UINT source_count,
                                    const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* source_sizes,
                                    D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        g_target_views_written.fetch_add(1);
    // The handles are translated on the stack, in pieces when a call has more ranges than fit.
    host::D3D12_CPU_DESCRIPTOR_HANDLE to[64], from[64];
    if (dest_count > 64 || source_count > 64) {
        XS_FIRST(4, "TODO d3d12_xs: CopyDescriptors with %u/%u ranges (more than 64)", dest_count, source_count);
        return;
    }
    uint64_t source_total = 0, dest_total = 0;
    for (UINT i = 0; i < source_count; ++i) {
        const UINT n = source_sizes ? source_sizes[i] : 1;
        DescriptorHeap* heap = heap_of(sources[i].ptr);
        if (n && (!heap || writable(heap, heap_index(heap, sources[i].ptr), n) < n)) {
            if (g_copies_clamped.fetch_add(1, std::memory_order_relaxed) < 4)
                xl::log("d3d12_xs: descriptor source range %u of %u exceeds its heap", i, source_count);
            return;
        }
        source_total += n;
    }
    for (UINT i = 0; i < dest_count; ++i)
        dest_total += dest_sizes ? dest_sizes[i] : 1;
    sync_count(kCountApiCopies);
    sync_count(kCountApiEntries, dest_total);
    if (source_total != dest_total) {
        if (g_copies_clamped.fetch_add(1, std::memory_order_relaxed) < 4)
            xl::log("d3d12_xs: descriptor ranges have unequal totals %llu/%llu", source_total, dest_total);
        return;
    }
    // A destination range that runs past the heap: piece by piece through the simple copy, which clamps (finding 12).
    // (A range across a window's gap needs nothing here: the mirror holds it whole and fan_out splits.)
    for (UINT i = 0; i < dest_count; i++) {
        DescriptorHeap* heap = heap_of(dests[i].ptr);
        const UINT n = dest_sizes ? dest_sizes[i] : 1;
        const uint32_t index = heap ? heap_index(heap, dests[i].ptr) : 0;
        if (heap && writable(heap, index, n) < n) {
            const UINT stride = descriptor_increment(device, type);
            copy_runs(dest_count, dests, dest_sizes, source_count, sources, source_sizes,
                      [&](UINT run, D3D12_CPU_DESCRIPTOR_HANDLE d, UINT doff, D3D12_CPU_DESCRIPTOR_HANDLE s, UINT soff,
                          UINT, UINT) {
                          copy_descriptors_simple_impl(run, {d.ptr + (SIZE_T)doff * stride},
                                                       {s.ptr + (SIZE_T)soff * stride}, type);
                      });
            return;
        }
    }
    for (UINT i = 0; i < source_count; ++i) {
        const UINT count = source_sizes ? source_sizes[i] : 1;
        if (count) {
            auto* heap = heap_of(sources[i].ptr);
            sync_copy_sources(heap, heap_index(heap, sources[i].ptr), count);
        }
    }
    // The write protocol (as copy_descriptors_simple_impl): the destinations' stripes, all at once and ascending, then
    // the texture copy lock; the destination entries begin under the stripes (S1 of the night4fix re-audit: they moved
    // only in the carry, after the host copy).
    EntryLocks stripes;
    for (UINT i = 0; i < dest_count; i++) {
        DescriptorHeap* heap = heap_of(dests[i].ptr);
        if (heap && heap->tag_gen) stripes.add(heap, heap_index(heap, dests[i].ptr), dest_sizes ? dest_sizes[i] : 1);
    }
    stripes.lock();
    Written written[64];
    TextureCopyLock texture_lock;   // claim, host copy and tracking in one hold (finding 7 of the second audit)
    for (UINT i = 0; i < source_count; i++) {
        texture_lock.take(heap_of(sources[i].ptr));
    }
    for (UINT i = 0; i < source_count; i++) {
        if (!source_slot(sources[i], &from[i])) {
            return;
        }
    }
    // The begun words of every destination entry, the ranges one after the other (`dfirst[i]`: range i's first).
    static thread_local std::vector<uint32_t> begun;
    uint32_t dfirst[64];
    begun.resize((size_t)dest_total);
    for (UINT i = 0, at = 0; i < dest_count; i++) {
        const UINT n = dest_sizes ? dest_sizes[i] : 1;
        dfirst[i] = at;
        if (!host_slot(dests[i], &to[i], &written[i], n, Begin::Write, ~0u, begun.data() + at)) {
            // (not expected: the ranges were checked above) the entries begun so far end invalid
            for (UINT k = 0; k < i; ++k) {
                DescriptorHeap* heap = written[k].heap;
                if (!heap->tag_gen) continue;
                for (UINT e = 0, m = dest_sizes ? dest_sizes[k] : 1; e < m; ++e) {
                    const uint32_t b = begun[dfirst[k] + e];
                    end_write(heap, written[k].entry + e, b,
                              (next_generation(b) & kTagGenerationMask) | (kInvalidBufferTagKind << 29));
                }
            }
            return;
        }
        at += n;
    }
    texture_copy_runs(dest_count, dests, dest_sizes, source_count, sources, source_sizes, false);
    const host::D3D12_DESCRIPTOR_HEAP_TYPE t = type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED
                                                   ? host::D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                                   : (host::D3D12_DESCRIPTOR_HEAP_TYPE)type;
    // The sources' publications before the host copy (U1, as copy_descriptors_simple_impl): one per source entry, the
    // ranges one after the other (`first[i]`: range i's first). A source rewritten during the copy leaves its
    // destination invalid.
    static thread_local std::vector<uint32_t> before;
    uint32_t first[64];
    before.resize((size_t)source_total);
    for (UINT i = 0, at = 0; i < source_count; ++i) {
        const UINT count = source_sizes ? source_sizes[i] : 1;
        first[i] = at;
        DescriptorHeap* heap = count ? heap_of(sources[i].ptr) : nullptr;   // (checked above when count > 0)
        const uint32_t index = heap ? heap_index(heap, sources[i].ptr) : 0;
        for (UINT k = 0; k < count; ++k) before[at + k] = heap->tag_gen ? publication_now(heap, index + k) : 0;
        at += count;
    }
    XS_PROBE_CALL("copy_descriptors: CopyDescriptors (into the mirror or a CPU heap)", nullptr, dest_count, t, source_count, g_host.device->CopyDescriptors(dest_count, to, dest_sizes, source_count, from, source_sizes, t));
    if (g_dred_markers && t == host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        dred::copy_ranges(dest_count, to, dest_sizes, source_count, from, source_sizes, g_host.increment[0]);
    }
    if (const uint32_t us = copy_stall_us()) {   // (tests only: XL_TEST_COPY_STALL_US)
        const uint64_t until = __rdtsc() + uint64_t(us) * 3000;
        while (__rdtsc() < until) YieldProcessor();
    }
    // The title's words of every destination entry: a carried inline CBV (16 bytes) or the entry's own identity. Without
    // this, descriptor_sync would later replace the host copy just made with whatever the words named before.
    // XL_TEST_RANGE_LOOKUP_OLD=1 (control of xstest --desc copies only): a run's snapshot looked up by its source handle
    // (the first range with that handle), as before night4fix; two ranges from one handle with different sizes compared
    // the wrong entries' publications.
    static const bool lookup_old = [] {
        wchar_t v[4];
        return GetEnvironmentVariableW(L"XL_TEST_RANGE_LOOKUP_OLD", v, 4) && v[0] == L'1';
    }();
    copy_runs(dest_count, dests, dest_sizes, source_count, sources, source_sizes,
              [&](UINT run, D3D12_CPU_DESCRIPTOR_HANDLE d, UINT doff, D3D12_CPU_DESCRIPTOR_HANDLE s, UINT soff, UINT dr,
                  UINT sr) {
                  DescriptorHeap* dh = heap_of(d.ptr);
                  DescriptorHeap* sh = heap_of(s.ptr);
                  if (dh && sh) {
                      uint32_t si = heap_index(sh, s.ptr) + soff, di = heap_index(dh, d.ptr) + doff;
                      UINT range = sr;
                      if (lookup_old) for (range = 0; range + 1 < source_count && sources[range].ptr != s.ptr;) ++range;
                      // the alias copy first, then the tags: what the copies read is what the words say (U1)
                      if (sh->has_alias_pages() || sh->alias_failed) alias_copy(dh, di, sh, si, run);
                      if (t == host::D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
                          d16s8_dsv_copy(dh, di, sh, si, run);   // the stencil-less marks follow the views
                      }
                      carry_view_tags(sh, si, dh, di, run, sh->tag_gen ? before.data() + first[range] + soff : nullptr,
                                      dh->tag_gen ? begun.data() + dfirst[dr] + doff : nullptr);
                  }
              });
    texture_copy_runs(dest_count, dests, dest_sizes, source_count, sources, source_sizes, true);
    for (UINT i = 0; i < dest_count; i++) {
        fan_out(written[i], dest_sizes ? dest_sizes[i] : 1, t);   // the windows of visible destination heaps
    }
}

// --- resources -------------------------------------------------------------------------------------------------
static void host_desc(const D3D12_RESOURCE_DESC* in, host::D3D12_RESOURCE_DESC* out) {
    memcpy(out, in, sizeof *out);
    out->Format = host_format(in->Format);
    out->Flags = host_resource_flags(in->Flags);
}

// How much memory resources take: the title asks this to lay out ITS memory (it places textures at addresses of
// its own with the sizes it gets here), so the answer is the console's layout, from the console SDK's layout
// library (xg_xs.dll), not the host's. Several descriptions are packed one after the other, each at its alignment.
// Buffers are their width on 64 KiB (the console's graphics page).
static D3D12_RESOURCE_ALLOCATION_INFO D3DAPI allocation_info(ID3D12Device*, UINT, UINT count,
                                                             const D3D12_RESOURCE_DESC* descs) {
    D3D12_RESOURCE_ALLOCATION_INFO result{0, 0};
    for (UINT i = 0; i < count; i++) {
        uint64_t size = 0, alignment = 0;
        if (descs[i].Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            size = descs[i].Width;
            alignment = descs[i].Alignment ? descs[i].Alignment : 65536;
        } else if (!xg_layout(&descs[i], &size, &alignment)) {
            // Without the library (or when it refuses): the host's numbers, better than none.
            host::D3D12_RESOURCE_DESC d;
            host_desc(&descs[i], &d);
            d.Alignment = 0;
            host::D3D12_RESOURCE_ALLOCATION_INFO info = g_host.device->GetResourceAllocationInfo(0, 1, &d);
            size = info.SizeInBytes;
            alignment = info.Alignment;
        }
        XS_FIRST(12, "d3d12_xs: GetResourceAllocationInfo(dimension %d, %llu x %u x %u, %u mips, format %u, flags %#x, "
                     "alignment %llu) -> %llu bytes at alignment %llu (the console's layout)",
                 (int)descs[i].Dimension, descs[i].Width, descs[i].Height, descs[i].DepthOrArraySize, descs[i].MipLevels,
                 (unsigned)descs[i].Format, (unsigned)descs[i].Flags, descs[i].Alignment, size, alignment);
        if (size == UINT64_MAX || !alignment) {
            return {UINT64_MAX, 0};
        }
        result.SizeInBytes = ((result.SizeInBytes + alignment - 1) & ~(alignment - 1)) + size;
        if (alignment > result.Alignment) {
            result.Alignment = alignment;
        }
    }
    return result;
}

static D3D12_RESOURCE_ALLOCATION_INFO D3DAPI allocation_info2(ID3D12Device8* device, UINT mask, UINT count,
                                                              const D3D12_RESOURCE_DESC1* descs,
                                                              D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    // The DESC1 of the PC begins with the plain description; each one is answered by itself for `each`.
    D3D12_RESOURCE_ALLOCATION_INFO result{0, 0};
    for (UINT i = 0; i < count; i++) {
        D3D12_RESOURCE_ALLOCATION_INFO one = allocation_info(device, mask, 1, (const D3D12_RESOURCE_DESC*)&descs[i]);
        if (one.SizeInBytes == UINT64_MAX || !one.Alignment) {
            return {UINT64_MAX, 0};
        }
        result.SizeInBytes = (result.SizeInBytes + one.Alignment - 1) & ~(one.Alignment - 1);
        if (each) {
            each[i] = {result.SizeInBytes, one.Alignment, one.SizeInBytes};
        }
        result.SizeInBytes += one.SizeInBytes;
        if (one.Alignment > result.Alignment) {
            result.Alignment = one.Alignment;
        }
    }
    return result;
}

// Pipelines the title made offline and stored (its shader cache): no description, but the console GPU's own state
// packet, the native instructions of each stage and their metadata. The host pipeline for one of these needs the
// state read back out of the packet's registers and the instructions translated (the shader work; everything is
// dumped for it: <name>.packet, <name>.<stage>.gpu, <name>.<stage>.meta). Until then the pipeline is a stand-in
// without a host object: a list that has it set leaves its draws out.
static std::atomic<uint64_t> g_offline_pipelines;
static void dump_stage(const char* stage, const D3D12XBOX_DESERIALIZE_SHADER& shader, char* names, size_t names_size) {
    static wchar_t dump_folder[MAX_PATH];
    static bool dumping = GetEnvironmentVariableW(L"XL_SHADER_DUMP", dump_folder, MAX_PATH) != 0;
    if (!shader.pGpuInstructions || !shader.GpuInstructionsSize) {
        return;
    }
    if (!dumping) {
        sprintf_s(names + strlen(names), names_size - strlen(names), " %s (%zu + %zu bytes)", stage,
                  shader.GpuInstructionsSize, shader.MetaDataSize);
        return;
    }
    char name[40], what[16];
    sprintf_s(what, "%s.gpu", stage);
    shader_dump_raw(what, shader.pGpuInstructions, shader.GpuInstructionsSize, name);
    if (shader.pMetaData && shader.MetaDataSize) {
        // the metadata goes under the name of its instructions
        static wchar_t folder[MAX_PATH];
        static bool have_folder = GetEnvironmentVariableW(L"XL_SHADER_DUMP", folder, MAX_PATH) != 0;
        if (have_folder) {
            wchar_t path[MAX_PATH + 80];
            swprintf_s(path, L"%s/%hs.%hs.meta", folder, name, stage);
            HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(file, shader.pMetaData, (DWORD)shader.MetaDataSize, &written, nullptr);
                CloseHandle(file);
            }
        }
    }
    sprintf_s(names + strlen(names), names_size - strlen(names), " %s %s (%zu + %zu bytes)", stage, name,
              shader.GpuInstructionsSize, shader.MetaDataSize);
}

static void offline_log(bool compute, const void* packet, SIZE_T packet_size, SIZE_T meta_size, const char* stages) {
    char name[40] = "";
    shader_dump_raw("packet", packet, packet_size, name);
    uint64_t number = g_offline_pipelines.fetch_add(1) + 1;
    if (number <= 8 || (number & (number - 1)) == 0) {
        xl::log("d3d12_xs: offline %s pipeline #%llu: state packet %s (%zu bytes, first words %08x %08x), metadata %zu "
                "bytes; stages:%s",
                compute ? "compute" : "graphics", number, name, (size_t)packet_size,
                packet && packet_size >= 4 ? *(const UINT*)packet : 0,
                packet && packet_size >= 8 ? ((const UINT*)packet)[1] : 0, (size_t)meta_size, stages);
    }
}

// XL_OFFLINE_PIPELINES=refuse (both kinds), refuse-graphics, refuse-compute, accept: the offline pipeline calls answer
// E_NOTIMPL with a null object, and the title then builds the same pipelines from its shader containers through the
// ordinary pipeline-state stream, where render state arrives as plain D3D12 structures (found in a reference
// project's notes, 2026-11-29; measured here in the game, README "Offline pipelines refused").
static const int kOfflineDefault = 0;   // accept (until a game run shows the fallback works)
static std::atomic<uint64_t> g_offline_refused[2];
static bool offline_refused(bool compute) {
    static const int mode = [] {
        wchar_t value[32] = L"";
        GetEnvironmentVariableW(L"XL_OFFLINE_PIPELINES", value, 32);
        const int m = !lstrcmpiW(value, L"accept")            ? 0
                      : !lstrcmpiW(value, L"refuse-graphics") ? 1
                      : !lstrcmpiW(value, L"refuse-compute")  ? 2
                      : !lstrcmpiW(value, L"refuse")          ? 3
                                                               : kOfflineDefault;
        xl::log("d3d12_xs: offline pipelines (Deserialize*PipelineStateX): %s",
                m == 0 ? "accepted" : m == 1 ? "graphics refused" : m == 2 ? "compute refused" : "refused");
        return m;
    }();
    return mode & (compute ? 2 : 1);
}
void offline_log_refused() {
    xl::log("d3d12_xs: offline pipelines refused (the title falls back to its containers): graphics %llu, compute %llu",
            g_offline_refused[0].load(), g_offline_refused[1].load());
}

static HRESULT D3DAPI deserialize_graphics(ID3D12Device*, const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state,
                                           REFIID iid, void** out) {
    if (!state) {
        return E_INVALIDARG;
    }
    if (offline_refused(false)) {
        g_offline_refused[0]++;
        if (out) {
            *out = nullptr;
        }
        return E_NOTIMPL;
    }
    char stages[400] = "";
    dump_stage("ps", state->PS, stages, sizeof stages);
    dump_stage("vs", state->VS, stages, sizeof stages);
    dump_stage("gs", state->GS, stages, sizeof stages);
    dump_stage("es", state->ES, stages, sizeof stages);
    dump_stage("hs", state->HS, stages, sizeof stages);
    dump_stage("ls", state->LS, stages, sizeof stages);
    dump_stage("fs", state->FS, stages, sizeof stages);
    offline_log(false, state->pPacket, state->PacketSize, state->MetaDataSize, stages);
    return pipeline_offline_graphics(state, iid, out);
}

static HRESULT D3DAPI deserialize_compute(ID3D12Device*, const D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE* state,
                                          REFIID iid, void** out) {
    if (!state) {
        return E_INVALIDARG;
    }
    if (offline_refused(true)) {
        g_offline_refused[1]++;
        if (out) {
            *out = nullptr;
        }
        return E_NOTIMPL;
    }
    char stages[120] = "";
    dump_stage("cs", state->CS, stages, sizeof stages);
    offline_log(true, state->pPacket, state->PacketSize, state->MetaDataSize, stages);
    return pipeline_offline_compute(state, iid, out);
}

static HRESULT D3DAPI create_derived(ID3D12Device*, ID3D12PipelineState* source, UINT count,
                                     const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC* descs, REFIID iid, void** out) {
    return pipeline_derive(source, count, descs, iid, out);
}

static HRESULT D3DAPI create_committed(ID3D12Device*, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                       const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                       const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out) {
    if (heap && desc) {
        XS_FIRST(16, "d3d12_xs: CreateCommittedResource(heap type %d, dimension %d, %llu x %u x %u, %u mips, format %u, "
                     "flags %#x, state %#x)",
                 (int)heap->Type, (int)desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize,
                 desc->MipLevels, (unsigned)desc->Format, (unsigned)desc->Flags, (unsigned)state);
    }
    return resource_create_committed(heap, flags, desc, initial_from_state(state), clear, iid, out);
}

// The same with a layout (enhanced barriers) and the DESC1 of the PC. Castable formats are passed to nobody yet:
// the host is asked for them when a view with another format fails.
static HRESULT D3DAPI create_committed3(ID3D12Device10*, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                        const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                        const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession*, UINT32 castable,
                                        DXGI_FORMAT*, const IID& iid, void** out) {
    if (heap && desc) {
        XS_FIRST(24, "d3d12_xs: CreateCommittedResource3(heap type %d flags %#x, dimension %d, %llu x %u x %u, %u mips, "
                     "format %u, flags %#x, layout %#x, %u castable formats)",
                 (int)heap->Type, (unsigned)flags, (int)desc->Dimension, desc->Width, desc->Height,
                 desc->DepthOrArraySize, desc->MipLevels, (unsigned)desc->Format, (unsigned)desc->Flags, (unsigned)layout,
                 castable);
    }
    return resource_create_committed(heap, flags, (const D3D12_RESOURCE_DESC*)desc, initial_from_layout(layout), clear,
                                     iid, out);
}

// Views of textures that have no resource object: the title describes the texture (a plain description and the
// address of its texels in title memory) and gets a descriptor. This title makes its surface textures this way.
// UNTIL TITLE TEXTURES ARE UPLOADED (README "Title memory the GPU reads as textures") the host entry is a null view
// of the right kind: a shader that samples it reads zeros. What is asked for is counted and the first ones logged.
static std::atomic<uint64_t> g_raw_views, g_raw_view_texels;

// Bytes per element of the buffer formats a view names (0: not a buffer format we translate).
static uint32_t buffer_format_bytes(host::DXGI_FORMAT f) {
    switch ((unsigned)f) {
    case 2: case 3: case 4: return 16;                         // R32G32B32A32
    case 6: case 7: case 8: return 12;                         // R32G32B32
    case 10: case 11: case 12: case 13: case 14: return 8;     // R16G16B16A16
    case 16: case 17: case 18: return 8;                       // R32G32
    case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33: case 34: case 35:
    case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: return 4;   // 32-bit formats
    case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57: case 58: case 59:
        return 2;                                              // 16-bit formats
    case 60: case 61: case 62: case 63: case 64: case 65: return 1;   // 8-bit formats
    default: return 0;
    }
}

// A view of a buffer in title memory: the host view of the region's buffer at the view's byte. Structured, raw and
// R32_TYPELESS views (the dword kinds: xs_dword_view.h) become dword views at the title's exact byte (any 4-byte start;
// before translator 118 they were raw views and null off 16 bytes: 405,938 null views in world run t1); typed views
// keep their format and must start on their element. Returns the host buffer and fills the description; null: the
// caller writes a null view (of the dword kind for a dword origin: raw_srv_write).
static host::ID3D12Resource* raw_buffer_view(const D3D12_RESOURCE_DESC* resource,
                                             const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view,
                                             host::D3D12_SHADER_RESOURCE_VIEW_DESC* out) {
    host::D3D12_SHADER_RESOURCE_VIEW_DESC& d = *out;
    d = {};
    d.ViewDimension = host::D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = view->Shader4ComponentMapping ? view->Shader4ComponentMapping : 0x1688;
    d.Format = host_format(view->Format);
    d.Buffer.FirstElement = view->Buffer.FirstElement;
    d.Buffer.NumElements = view->Buffer.NumElements;
    d.Buffer.StructureByteStride = view->Buffer.StructureByteStride;
    d.Buffer.Flags = (host::D3D12_BUFFER_SRV_FLAGS)view->Buffer.Flags;
    const DwordOrigin origin = dword_origin(view->Buffer.StructureByteStride, view->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW,
                                            d.Format);
    if (origin == kDwordTypeless) {
        // A typeless "typed" view (the title's vertex data of the start screen's composite, found with XL_FRAME_DUMP):
        // the host has no typeless typed view (it would be invalid); on the console it reads 32-bit words.
        g_raw_from_typeless.fetch_add(1, std::memory_order_relaxed);
    }
    const uint32_t element = origin == kDwordStructured ? d.Buffer.StructureByteStride
                           : origin != kDwordTyped ? 4u : buffer_format_bytes(d.Format);
    if (!element) {
        return nullptr;
    }
    if (!d.Buffer.NumElements) {
        d.Buffer.NumElements = (UINT)(resource->Width / element);
    }
    const uint64_t at = view->ResourceLocation;
    const uint64_t end = (d.Buffer.FirstElement + d.Buffer.NumElements) * (uint64_t)element;
    const Region* g = d.Buffer.NumElements ? region_find(at) : nullptr;
    if (d.Buffer.NumElements && (!g || (g->kind == kRegionPaged && at + end > g->base + region_size(g)))) {
        g = mem::pinned_region(at, end, true);
    }
    if (!g || at + end > g->base + region_size(g)) {
        g_raw_buffers_unbacked++;
        XS_FIRST(16, "d3d12_xs: placed buffer SRV at title address %#llx (format %u, %llu bytes from element %llu): %s: a null view",
                 at, (unsigned)view->Format, (unsigned long long)end, (unsigned long long)view->Buffer.FirstElement,
                 g ? "past the end of its region" : "no host buffer there");
        mem::unresolved(at, mem::U_RAW_SRV);
        return nullptr;
    }
    const uint64_t offset = at - g->base + (g->host_gpu - g->buffer->GetGPUVirtualAddress());
    if (origin != kDwordTyped) {
        // a dword view at the view's first byte (the region check above covers it: at + end within the region)
        const uint64_t first_byte = d.Buffer.FirstElement * element;
        DwordView v;
        const DwordSpan rule = dword_span(offset + first_byte, uint64_t(d.Buffer.NumElements) * element,
                                          g->buffer->GetDesc().Width, origin == kDwordStructured, &v);
        if (!dword_counted(rule, v, origin, at + first_byte)) {
            if (rule == DwordSpan::NotOn4) g_raw_buffers_misaligned++;
            XS_FIRST(16, "d3d12_xs: placed buffer SRV at title address %#llx (format %u, first %llu, %u elements, stride %u, "
                         "flags %#x) at host byte %#llx: %s: a null view",
                     at, (unsigned)view->Format, (unsigned long long)view->Buffer.FirstElement, view->Buffer.NumElements,
                     view->Buffer.StructureByteStride, (unsigned)view->Buffer.Flags,
                     (unsigned long long)(offset + first_byte), dword_span_reason(rule));
            return nullptr;
        }
        if (view->Shader4ComponentMapping && view->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
            g_dword_mapping.fetch_add(1, std::memory_order_relaxed);
        dword_srv_desc(&d, v);
        g_raw_buffers++;
        return g->buffer;
    }
    if (offset % element) {
        g_raw_buffers_misaligned++;
        XS_FIRST(16, "d3d12_xs: placed buffer SRV at title address %#llx (format %u, first %llu, %u elements, stride %u, "
                     "flags %#x): its host offset %#llx is not on its %u-byte element: a null view",
                 at, (unsigned)view->Format, (unsigned long long)view->Buffer.FirstElement, view->Buffer.NumElements,
                 view->Buffer.StructureByteStride, (unsigned)view->Buffer.Flags, offset, element);
        return nullptr;
    }
    d.Buffer.FirstElement += offset / element;
    g_raw_buffers++;
    return g->buffer;
}
static void raw_srv_write(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view,
                          D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    if (!resource || !view ||
        !host_slot(dest, &slot, &written, 1,
                   view->ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
                           view->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE
                       ? Begin::Self16 : Begin::Self)) {   // (16 console bytes; srv_sixteen)
        return;
    }
    g_raw_views.fetch_add(1, std::memory_order_relaxed);
    g_raw_view_texels.fetch_add(resource->Width * resource->Height, std::memory_order_relaxed);
    XS_FIRST(32, "d3d12_xs: raw placed SRV at %#zx: texels at title address %#llx, dimension %d, %llu x %u x %u, %u mips, "
                 "format %u, flags %#x, layout %d; view dimension %d, format %u, mapping %#x, image format %d, memory type %u",
             dest.ptr, view->ResourceLocation, (int)resource->Dimension, resource->Width, resource->Height,
             resource->DepthOrArraySize, resource->MipLevels, (unsigned)resource->Format, (unsigned)resource->Flags,
             (int)resource->Layout, (int)view->ViewDimension, (unsigned)view->Format, view->Shader4ComponentMapping,
             (int)view->ImageFormat, view->MemoryType);
    // Buffers: a view of the region's buffer (zero copies). Textures: the host texture of the title's texels, uploaded
    // once (xs_texture.cpp). Written into the visible heap and its CPU-only mirror (copies read the mirror).
    host::D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    host::ID3D12Resource* h = nullptr;
    if (view->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        h = raw_buffer_view(resource, view, &d);
    } else {
        DescriptorHeap* heap = heap_of(dest.ptr);
        bool written = false;
        h = texture_view(resource, view, &d, heap, heap_index(heap, dest.ptr), &written);
        if (written) {
            return;   // the texture path wrote the slot (and its mirror) itself, under its lock
        }
    }
    if (!h) {
        memcpy(&d, view, sizeof d);   // the console's description begins with the PC's
        d.Format = host_format(view->Format);
        if (d.ViewDimension == host::D3D12_SRV_DIMENSION_BUFFER) {
            null_view_said(V_SRV, "a raw buffer view of title memory no host buffer covers", (unsigned)view->Format, 0);
        } else if (!t_redo) {
            // srvfix diagnostic: a raw texture view the layer leaves null (its class is then R32_UINT's, null_srv_desc)
            static std::atomic<int> said;
            if (said.fetch_add(1, std::memory_order_relaxed) < 32)
                xl::log("d3d12_xs: raw placed texture SRV at title address %#llx (dimension %d, view format %u, resource format "
                        "%u, %llu x %u) becomes a null R32_UINT view: %s", (unsigned long long)view->ResourceLocation,
                        (int)view->ViewDimension, (unsigned)view->Format, (unsigned)resource->Format, resource->Width,
                        resource->Height, texture_view_null_why() ? texture_view_null_why() : "?");
        }
        if (d.ViewDimension == host::D3D12_SRV_DIMENSION_BUFFER &&
            dword_origin(view->Buffer.StructureByteStride, view->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW, d.Format) != kDwordTyped) {
            null_dword_srv(&d);   // (the null stand-in of a dword kind)
            if (!t_redo) g_dword_written[kDwordNull].fetch_add(1, std::memory_order_relaxed);
            const auto& b = view->Buffer;
            const uint64_t elem = b.StructureByteStride ? b.StructureByteStride : 4;
            DwordView poison;
            if (host::ID3D12Resource* p = poison_view(uint64_t(b.NumElements ? b.NumElements : resource->Width / elem) * elem,
                                                      &poison, 0))
                dword_srv_desc(&d, poison), h = p;   // (XL_NULL_STANDIN_POISON=1, diagnosis)
        } else {
            null_srv_desc(&d, d.ViewDimension);
        }
    }
    note_float_view(written.heap, written.entry, d, h != nullptr);
    XS_PROBE_CALL("create_raw_srv: CreateShaderResourceView", h, d.Format, d.ViewDimension, d.Texture2D.MostDetailedMip | (uint64_t)d.Texture2D.MipLevels << 32, g_host.device->CreateShaderResourceView(h, &d, slot));
    if (g_dred_markers) {
        uint64_t at = 0;
        if (h && dword_view(d)) {
            const auto& b = view->Buffer;
            const unsigned stride = b.StructureByteStride ? b.StructureByteStride : 4;
            if (b.FirstElement <= (UINT64_MAX - view->ResourceLocation) / stride)
                at = view->ResourceLocation + b.FirstElement * stride;
        }
        dred::write(slot, h, &d, at);
    }
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}
static void D3DAPI create_raw_srv(ID3D12Device*, const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC* view,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    // srvfix: the GPU-written target at a texture view's address realised BEFORE the begin (outside every entry stripe,
    // never in plain_write's redo): its view is then the target's, not a null R32_UINT stand-in (xs_texture.cpp)
    if (resource && view && view->ViewDimension != D3D12_SRV_DIMENSION_BUFFER &&
        view->ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
        texture_target_realize(resource, view);   // (srvfix2: the target whose description is the view's)
    plain_write([&] { raw_srv_write(resource, view, dest); });
}

// CreatePlacedRawUnorderedAccessViewX: an unordered-access view of title memory named by its address, without a
// resource object (the counterpart of create_raw_srv for what the GPU writes).
// - Buffers: a raw/typed/structured UAV of the region's host buffer with the element offset added, exactly as raw SRVs
//   (zero copies: pools, page-mapped regions and video-memory pools are all one UAV-capable host buffer each). A
//   counter at CounterResourceLocation must lie in the same host buffer on a 4 KiB boundary (the host's rule); else the
//   view is made without one (counted).
// - Textures: the GPU-written texture placed at that address (render target / UAV texture of the title: the home's
//   target), viewed in the UAV's format when it is of the same family. A texture the GPU would write where no placed
//   resource is (no host texture of ours exists for those bytes) gets a null view, counted and said: TODO when the title
//   is seen to do it (the first calls are logged with their description).
static std::atomic<uint64_t> g_raw_uavs, g_raw_uav_buffers, g_raw_uav_buffers_unbacked, g_raw_uav_textures,
    g_raw_uav_textures_untargeted, g_raw_uav_counters_dropped, g_raw_uav_structured_raw;
std::atomic<uint64_t> g_raw_uav_empty;   // placed buffer UAVs of no element written as null views (XsTestCounter)
// XL_EMPTY_UAV_NULL=0: a placed buffer UAV of no element (NumElements 0 over a resource narrower than one element) stays
// "a raw buffer view of title memory no host buffer covers", a raw reader refused as unbacked: the order before
// 2026-12-05; control of xstest --raw-outputs case 10 only.
static bool empty_uav_null() {
    static const bool on = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_EMPTY_UAV_NULL", v, 8) && v[0] == L'0');
    }();
    return on;
}
// XL_PLACED_STRUCTURED_RAW=0: placed structured UAVs stay structured (the order before 2026-12-02; the raw alias then
// serves raw programs at each dispatch through a bind-ring copy). Control of xstest --raw-outputs.
static bool placed_structured_raw() {
    static const bool on = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_PLACED_STRUCTURED_RAW", v, 8) && v[0] == L'0');
    }();
    return on;
}
static void raw_uav_write(const D3D12_RESOURCE_DESC* resource, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC* view,
                          D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    if (!resource || !view) return;
    const bool buffer = view->ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    host::D3D12_CPU_DESCRIPTOR_HANDLE slot;
    Written written;
    uint32_t begun = 0;   // (as create_uav)
    if (!host_slot(dest, &slot, &written, 1, buffer ? Begin::Write : Begin::Self, ~0u, &begun)) {
        return;
    }
    if (buffer) {
        write_float_bits(written.heap, written.entry, 1);
        test_stall(g_test_begin_stall_us);
    }
    g_raw_uavs.fetch_add(1, std::memory_order_relaxed);
    XS_FIRST(16, "d3d12_xs: raw placed UAV at %#zx: title address %#llx (counter %#llx), dimension %d, %llu x %u x %u, %u "
                 "mips, format %u, flags %#x, layout %d; view dimension %d, format %u, first element %llu, elements %u, "
                 "stride %u, flags %#x, memory type %u",
             dest.ptr, view->ResourceLocation, view->CounterResourceLocation, (int)resource->Dimension, resource->Width,
             resource->Height, resource->DepthOrArraySize, resource->MipLevels, (unsigned)resource->Format,
             (unsigned)resource->Flags, (int)resource->Layout, (int)view->ViewDimension, (unsigned)view->Format,
             buffer ? view->Buffer.FirstElement : 0ull, buffer ? view->Buffer.NumElements : 0u,
             buffer ? view->Buffer.StructureByteStride : 0u, buffer ? (unsigned)view->Buffer.Flags : 0u, view->MemoryType);
    static_assert(offsetof(D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC, ResourceLocation) >= sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC));
    host::D3D12_UNORDERED_ACCESS_VIEW_DESC d{};   // the host's has grown a member; the console's begins with the PC's
    memcpy(&d, view, sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC));
    d.Format = host_format(view->Format);
    host::ID3D12Resource* h = nullptr;
    host::ID3D12Resource* counter = nullptr;
    host::ID3D12Resource* ref = nullptr;   // a reference we hold while the view is written
    const char* bad = nullptr;
    RawUav alias_failure = RawUav::Original;
    bool empty = false;   // a buffer view of no element: the title's own null view (below)
    // (a dword kind: structured, raw, R32_TYPELESS; XL_PLACED_STRUCTURED_RAW=0 keeps a structured view stride-S, the
    // control of xstest --raw-outputs: its dword alias then serves the translations)
    DwordOrigin dword_kind = buffer ? dword_origin(view->Buffer.StructureByteStride, view->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW,
                                                   d.Format) : kDwordTyped;
    if (dword_kind == kDwordStructured && !placed_structured_raw()) dword_kind = kDwordTyped;
    if (buffer) {
        g_raw_uav_buffers.fetch_add(1, std::memory_order_relaxed);
        uint32_t element;
        if (dword_kind == kDwordStructured || (dword_kind == kDwordTyped && d.Buffer.StructureByteStride)) {
            element = d.Buffer.StructureByteStride;
            d.Format = host::DXGI_FORMAT_UNKNOWN;
            d.Buffer.Flags = host::D3D12_BUFFER_UAV_FLAG_NONE;
        } else if (dword_kind != kDwordTyped) {
            element = 4;   // raw, or a typeless "typed" view that reads 32-bit words (as create_raw_srv)
        } else {
            element = buffer_format_bytes(d.Format);
        }
        if (!d.Buffer.NumElements && element && resource->Width / element <= UINT32_MAX) {
            d.Buffer.NumElements = (UINT)(resource->Width / element);
        }
        const uint64_t at = view->ResourceLocation;
        const uint64_t limit = element ? (UINT64_MAX - at) / element : 0;
        const bool extent = d.Buffer.FirstElement > limit || d.Buffer.NumElements > limit - d.Buffer.FirstElement ||
                            (!d.Buffer.NumElements && element && resource->Width / element > UINT32_MAX);
        const uint64_t end = extent ? 0 : (d.Buffer.FirstElement + d.Buffer.NumElements) * uint64_t(element);
        const Region* g = end && d.Buffer.NumElements ? region_find(at) : nullptr;
        if (end && d.Buffer.NumElements && (!g || (g->kind == kRegionPaged && at + end > g->base + region_size(g)))) {
            g = mem::pinned_region(at, end, true);
        }
        if (!element) {
            bad = "a buffer format with no element size of ours";
            alias_failure = RawUav::Unsupported;
        } else if (extent) {
            bad = "a buffer UAV extent overflows";
            alias_failure = RawUav::Extent;
        } else if (!d.Buffer.NumElements && empty_uav_null()) {
            // A view of no element (NumElements 0 over a resource narrower than one element: the geometry-pool writers
            // 5f05e50f1a65d821, ebad65b1c9448167, d198d70b65873618 of world run r1, 2026-12-05, slot 2, structured stride
            // 16, at a title address). The console's descriptor then has no records: every load reads 0, every store and
            // atomic is dropped and the size query says 0, the same as a null descriptor whatever its address. So it is
            // the title's own null view, not a refusal of ours: a null view of its kind (a null dword view for a dword
            // kind, whose alias is itself; the null dword alias for a typed one, alias_write title_null).
            empty = true;
        } else if (dword_kind == kDwordTyped && d.Format != host::DXGI_FORMAT_UNKNOWN && !format_usable(d.Format, V_UAV)) {
            g_typed_buffer_uavs_refused.fetch_add(1, std::memory_order_relaxed);
            bad = "the host has no typed unordered access in this format (a typed buffer view)";
            alias_failure = RawUav::Unsupported;
        } else if (!g || at + end > g->base + region_size(g)) {
            g_raw_uav_buffers_unbacked.fetch_add(1, std::memory_order_relaxed);
            mem::unresolved(at, mem::U_RAW_SRV);
            bad = "a raw buffer view of title memory no host buffer covers";
        } else if (!(g->buffer->GetDesc().Flags & host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            bad = "title memory whose host buffer takes no unordered access (an upload block)";
        } else if (dword_kind != kDwordTyped) {
            // a dword view at the view's first byte, the counter attached when it lies in the same host buffer on 4 KiB
            // (the host's rule) and the title's view is structured (gate M1: a dword view carries it, as the stride-S
            // view did); else dropped and counted, as before
            const uint64_t offset = at - g->base + (g->host_gpu - g->buffer->GetGPUVirtualAddress());
            const uint64_t first_byte = d.Buffer.FirstElement * element;
            DwordView v;
            const DwordSpan rule = dword_span(offset + first_byte, uint64_t(d.Buffer.NumElements) * element,
                                              g->buffer->GetDesc().Width, dword_kind == kDwordStructured, &v);
            if (!dword_counted(rule, v, dword_kind, at + first_byte)) {
                if (rule == DwordSpan::NotOn4) g_raw_buffers_misaligned++;
                bad = rule == DwordSpan::NotOn4 ? "a dword view not on 4 bytes" : rule == DwordSpan::Huge
                    ? "a dword view of 4 GiB or more" : "a buffer UAV extent exceeds its host buffer";
                alias_failure = dword_alias_failure(rule);
            } else {
                h = g->buffer;
                dword_uav_desc(&d, v);
                if (view->CounterResourceLocation) {
                    const Region* c = region_find(view->CounterResourceLocation);
                    const uint64_t counter_offset =
                        c ? view->CounterResourceLocation - c->base + (c->host_gpu - c->buffer->GetGPUVirtualAddress()) : 1;
                    if (c && c->buffer == g->buffer && dword_kind == kDwordStructured && !(counter_offset & 4095)) {
                        counter = c->buffer;
                        d.Buffer.CounterOffsetInBytes = counter_offset;
                    } else {
                        g_raw_uav_counters_dropped.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (dword_kind == kDwordStructured) g_raw_uav_structured_raw.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            const uint64_t offset = at - g->base + (g->host_gpu - g->buffer->GetGPUVirtualAddress());
            const uint64_t host_width = g->buffer->GetDesc().Width;
            const uint64_t host_elements = offset <= host_width ? (host_width - offset) / element : 0;
            if (d.Buffer.FirstElement > host_elements || d.Buffer.NumElements > host_elements - d.Buffer.FirstElement) {
                bad = "a buffer UAV extent exceeds its host buffer";
                alias_failure = RawUav::Extent;
            } else if (offset % element) {
                g_raw_buffers_misaligned++;
                bad = "a typed buffer view not on an element of its host buffer";
                alias_failure = RawUav::Alignment;
            } else {
                d.Buffer.FirstElement += offset / element;
                h = g->buffer;
                if (view->CounterResourceLocation) {
                    const Region* c = region_find(view->CounterResourceLocation);
                    const uint64_t counter_offset =
                        c ? view->CounterResourceLocation - c->base + (c->host_gpu - c->buffer->GetGPUVirtualAddress()) : 1;
                    if (c && c->buffer == g->buffer && d.Buffer.StructureByteStride && !(counter_offset & 4095)) {
                        counter = c->buffer;
                        d.Buffer.CounterOffsetInBytes = counter_offset;
                    } else {
                        g_raw_uav_counters_dropped.fetch_add(1, std::memory_order_relaxed);
                        d.Buffer.CounterOffsetInBytes = 0;
                    }
                }
                // (typed views, and the stride-S structured view of the XL_PLACED_STRUCTURED_RAW=0 control: its dword
                // alias, xs_alias.cpp, serves the translations)
            }
        }
    } else {
        g_raw_uav_textures.fetch_add(1, std::memory_order_relaxed);
        ref = texture_target_ref(view->ResourceLocation);
        const host::DXGI_FORMAT own = ref ? ref->GetDesc().Format : host::DXGI_FORMAT_UNKNOWN;
        if (!ref) {
            g_raw_uav_textures_untargeted.fetch_add(1, std::memory_order_relaxed);
            bad = "TODO: a texture the GPU writes where no placed resource of the title is (no host texture there)";
        } else if (!(ref->GetDesc().Flags & host::D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            bad = "the texture placed there takes no unordered access on the host";
        } else if (d.Format == host::DXGI_FORMAT_UNKNOWN || !format_usable(d.Format, V_UAV)) {
            bad = "the host has no typed unordered access in this format";
        } else if (d.Format != own && !texture_same_family(d.Format, own)) {
            bad = "a view format of another family than the placed texture's";
        } else {
            h = ref;
        }
    }
    if (bad) {
        null_view_said(V_UAV, bad, (unsigned)view->Format, (unsigned)d.Format);
        null_uav_desc(&d, (host::D3D12_UAV_DIMENSION)view->ViewDimension);
        h = counter = nullptr;
        if (dword_kind != kDwordTyped) {
            // the null stand-in of a dword kind; a translation that writes it is refused (its stores would land on the
            // console), as before: the alias kind says unbacked
            null_dword_uav(&d);
            if (!t_redo) g_dword_written[kDwordNull].fetch_add(1, std::memory_order_relaxed);
            if (alias_failure == RawUav::Original) alias_failure = RawUav::Unbacked;
        }
    } else if (empty) {
        h = counter = nullptr;
        if (dword_kind != kDwordTyped) {
            null_dword_uav(&d);
            if (!t_redo) g_dword_written[kDwordNull].fetch_add(1, std::memory_order_relaxed);
        } else {
            // (a null typed view keeps its format when the host takes it; the host removes the device for a view of no
            // elements, so it has one, as every null buffer view of ours)
            const host::DXGI_FORMAT format = d.Format;
            const UINT stride = d.Buffer.StructureByteStride;
            null_uav_desc(&d, host::D3D12_UAV_DIMENSION_BUFFER);
            if (stride) d.Format = host::DXGI_FORMAT_UNKNOWN, d.Buffer.StructureByteStride = stride;
            else if (format != host::DXGI_FORMAT_UNKNOWN && format_usable(format, V_UAV)) d.Format = format;
        }
        if (!t_redo) g_raw_uav_empty.fetch_add(1, std::memory_order_relaxed);
    }
    {
        std::optional<EntryLock> lock;   // (the host view and the end of its publication, as create_uav)
        bool current = true;
        if (buffer) {
            lock.emplace(written.heap, written.entry);
            current = !written.heap->tag_gen || write_current(written.heap, written.entry, begun);
        }
        if (current) {
            XS_PROBE_CALL("create_raw_uav: CreateUnorderedAccessView", h, d.Format, d.ViewDimension, counter, g_host.device->CreateUnorderedAccessView(h, counter, &d, slot));
            if (g_dred_markers) {
                dred::write(slot, h, &d, counter, buffer ? view->ResourceLocation : 0);
            }
            // (a placed view names title memory; one of no element is the title's own null view)
            note_uav_channels(written, h, d, bad ? UavNull::Layer : empty ? UavNull::Title : UavNull::None);
            if (buffer) {
                alias_write(written.heap, written.entry, h, d,
                            counter_blocks_alias(view->CounterResourceLocation != 0, counter != nullptr, h, d) ? RawUav::Counter
                                                                                                         : alias_failure,
                            empty);
                const uint32_t bits = view->CounterResourceLocation ? 0 : d16_uint_bits(h, d, empty);
                test_stall(g_test_end_stall_us);
                uint64_t at = 0, bytes = 0;
                if (h)
                    title_buffer_range(view->ResourceLocation, view->Format, view->Buffer.FirstElement, view->Buffer.NumElements,
                                       view->Buffer.StructureByteStride, (view->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0,
                                       &at, &bytes);
                if (written.heap->tag_gen) end_buffer_uav(written, begun, bits, at, bytes);
            }
        }
    }
    fan_out(written, 1, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (ref) {
        ref->Release();
    }
}
static void D3DAPI create_raw_uav(ID3D12Device*, const D3D12_RESOURCE_DESC* resource,
                                  const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC* view, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    plain_write([&] { raw_uav_write(resource, view, dest); });
}
void raw_uav_log() {
    xl::log("d3d12_xs raw placed UAVs: %llu (buffers %llu, of them without a host buffer %llu, counters dropped %llu; "
            "textures %llu, of them where no placed texture is %llu)",
            g_raw_uavs.load(), g_raw_uav_buffers.load(), g_raw_uav_buffers_unbacked.load(),
            g_raw_uav_counters_dropped.load(), g_raw_uav_textures.load(), g_raw_uav_textures_untargeted.load());
    xl::log("d3d12_xs raw placed structured UAVs written as dword views: %llu; buffer UAVs of no element written as the "
            "title's null views: %llu%s", g_raw_uav_structured_raw.load(), g_raw_uav_empty.load(),
            empty_uav_null() ? "" : " (XL_EMPTY_UAV_NULL=0: refused as unbacked)");
}

static HRESULT D3DAPI create_committed_x(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
                                         const D3D12XBOX_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                         const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out) {
    // The console's description is the PC's with colour-compression options behind it.
    return create_committed(device, heap, flags, (const D3D12_RESOURCE_DESC*)desc, state, clear, iid, out);
}

static HRESULT D3DAPI create_placed_x(ID3D12Device*, D3D12_GPU_VIRTUAL_ADDRESS address, const D3D12_RESOURCE_DESC* desc,
                                      D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid,
                                      void** out) {
    return resource_create_placed(address, desc, initial_from_state(state), iid, out);
}

// The same with a layout instead of a state (enhanced barriers); the description is the DESC1 of the PC, whose
// beginning is the plain description.
static HRESULT D3DAPI create_placed_x1(ID3D12Device11*, D3D12_GPU_VIRTUAL_ADDRESS address, const D3D12_RESOURCE_DESC1* desc,
                                       D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE*, REFIID iid, void** out) {
    static_assert((int)D3D12_BARRIER_LAYOUT_COPY_DEST == (int)host::D3D12_BARRIER_LAYOUT_COPY_DEST &&
                  (int)D3D12_BARRIER_LAYOUT_SHADER_RESOURCE == (int)host::D3D12_BARRIER_LAYOUT_SHADER_RESOURCE &&
                  (int)D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON == (int)host::D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON);
    return resource_create_placed(address, (const D3D12_RESOURCE_DESC*)desc, initial_from_layout(layout), iid, out);
}

static HRESULT D3DAPI create_fence(ID3D12Device*, UINT64 initial, D3D12_FENCE_FLAGS flags, REFIID iid, void** out) {
    return fence_create(initial, flags, iid, out);
}

static HRESULT D3DAPI create_query_heap(ID3D12Device*, const D3D12_QUERY_HEAP_DESC* desc, REFIID iid, void** out) {
    return query_heap_create(desc, iid, out);
}
static HRESULT D3DAPI create_command_signature(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                               ID3D12RootSignature* root, REFIID iid, void** out) {
    return command_signature_create(desc, root, iid, out);
}

static HRESULT D3DAPI removed_reason(ID3D12Device*) { return g_host.device->GetDeviceRemovedReason(); }

// Footprints as the console lays them out: rows at a 256-byte pitch like the PC's, but subresources one after the
// other at 256-byte placement (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT is 256 in the console's header, 512 on the PC).
// The title lays out its upload buffers by these numbers, so they are the console's: each subresource is asked of the
// host alone (pitch, rows, row size) and placed here. Copies at offsets the host's rule does not allow are possible
// where the host reports OPTIONS13.UnrestrictedBufferTextureCopyPitchSupported (this RTX 5080 with the Agility SDK
// does; the host device line in the log says it); without it they are counted in copy_location.
static void D3DAPI copyable_footprints(ID3D12Device*, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count,
                                       UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows,
                                       UINT64* row_sizes, UINT64* total) {
    host::D3D12_RESOURCE_DESC d;
    host_desc(desc, &d);
    UINT64 at = base, end = base;
    bool valid = true;
    for (UINT i = 0; i < count; i++) {
        host::D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT row_count = 0;
        UINT64 row_size = 0, bytes = 0;
        g_host.device->GetCopyableFootprints(&d, first + i, 1, 0, &layout, &row_count, &row_size, &bytes);
        if (bytes == UINT64_MAX) {
            valid = false;
        }
        at = (at + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        if (layouts) {
            layouts[i].Offset = at;
            memcpy(&layouts[i].Footprint, &layout.Footprint, sizeof layouts[i].Footprint);
        }
        if (rows) {
            rows[i] = row_count;
        }
        if (row_sizes) {
            row_sizes[i] = row_size;
        }
        end = at + bytes;
        at = end;
    }
    if (total) {
        *total = valid ? end - base : UINT64_MAX;
    }
}

// What a heap type is as a custom heap. The console's memory is one pool that CPU and GPU share (pool L0). The
// answers are the SDK's own PC driver's (xstest prints both): write-combined for DEFAULT and UPLOAD, write-back for
// READBACK.
static D3D12_HEAP_PROPERTIES D3DAPI custom_heap_properties(ID3D12Device*, UINT, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = D3D12_HEAP_TYPE_CUSTOM;
    p.CPUPageProperty = type == D3D12_HEAP_TYPE_READBACK ? D3D12_CPU_PAGE_PROPERTY_WRITE_BACK
                                                         : D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    p.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    p.CreationNodeMask = 1;
    p.VisibleNodeMask = 1;
    return p;
}

static HRESULT D3DAPI make_resident(ID3D12Device*, UINT, ID3D12Pageable* const*) { return S_OK; }
static HRESULT D3DAPI evict(ID3D12Device*, UINT, ID3D12Pageable* const*) { return S_OK; }  // residency is ours (vram)
static HRESULT D3DAPI stable_power(ID3D12Device*, BOOL) { return S_OK; }
static LUID D3DAPI adapter_luid(ID3D12Device*) { return g_host.device->GetAdapterLuid(); }

// --- console-only device calls ---------------------------------------------------------------------------------
static UINT64 D3DAPI driver_hint(ID3D12Device*, UINT64 feature, UINT64 value) {
    XS_FIRST(8, "d3d12_xs: SetDriverHintX(%llu, %llu): noted, nothing to do on the host", feature, value);
    return 0;
}
static void D3DAPI hang_callbacks(ID3D12Device*, D3D12XBOX_HANGBEGINCALLBACK, D3D12XBOX_HANGPRINTCALLBACK,
                                  D3D12XBOX_HANGDUMPCALLBACK) {}
static void D3DAPI set_debug_flags(ID3D12Device*, D3D12XBOX_DEBUG_FLAGS) {}
static void D3DAPI set_debug_callback(ID3D12Device*, D3D12XBOX_DEBUG_CALLBACK, void*) {}
static void D3DAPI manual_tlb(ID3D12Device*, BOOL) {}
static HRESULT D3DAPI memory_priority(ID3D12Device*, UINT) { return S_OK; }

static void D3DAPI hardware_configuration(ID3D12Device*, D3D12XBOX_GPU_HARDWARE_CONFIGURATION* configuration) {
    // What the title is told it runs on: XL_CONSOLE=series-s answers as the smaller console (lower resolutions).
    wchar_t value[16];
    bool series_s = GetEnvironmentVariableW(L"XL_CONSOLE", value, 16) && !lstrcmpiW(value, L"series-s");
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    configuration->GpuFrequency = (UINT64)frequency.QuadPart;   // our GPU timestamps are the host's clock
    configuration->HardwareVersion = series_s ? D3D12XBOX_HARDWARE_VERSION_XBOX_SCARLETT_LOCKHART
                                           : D3D12XBOX_HARDWARE_VERSION_XBOX_SCARLETT_ANACONDA;
    XS_FIRST(2, "d3d12_xs: GetGpuHardwareConfigurationX -> %s", series_s ? "Series S" : "Series X");
}

// Page pools: the title registers ranges of its memory whose pages it will map into other addresses on the GPU's
// timeline (CopyPageMappingsBatchX). Kept as a list; the mapping itself is the README's "Title memory" section.
struct PagePool { uint64_t address; uint32_t pages; };
static PagePool g_page_pools[64];
static HRESULT D3DAPI register_page_pool(ID3D12Device*, D3D12_GPU_VIRTUAL_ADDRESS address, UINT pages, HANDLE* handle) {
    for (uintptr_t i = 1; i < 64; i++) {
        if (!g_page_pools[i].pages) {
            g_page_pools[i] = {address, pages};
            if (handle) {
                *handle = (HANDLE)i;
            }
            xl::log("d3d12_xs: RegisterPagePoolX(%#llx, %u pages of 64 KiB = %.0f MiB) -> pool %zu", address, pages,
                    pages / 16.0, (size_t)i);
            return S_OK;
        }
    }
    return E_OUTOFMEMORY;
}
static HRESULT D3DAPI unregister_page_pool(ID3D12Device*, HANDLE handle) {
    if ((uintptr_t)handle < 64) {
        g_page_pools[(uintptr_t)handle] = {};
    }
    return S_OK;
}

static HRESULT D3DAPI set_frame_interval(ID3D12Device*, IDXGIOutput*, UINT microseconds, UINT period,
                                         D3D12XBOX_FRAME_INTERVAL_FLAGS flags) {
    return frame_interval(microseconds, period, flags);
}
static HRESULT D3DAPI schedule_frame_event(ID3D12Device*, D3D12XBOX_FRAME_EVENT_TYPE type, UINT offset,
                                           D3D12XBOX_SCHEDULE_FRAME_OBJECT_LIST* list,
                                           D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAGS flags) {
    if (list && list->Count) {
        XS_FIRST(4, "TODO d3d12_xs: ScheduleFrameEventX with %u objects to signal", list->Count);
    }
    return frame_schedule(type, offset, flags);
}
static HRESULT D3DAPI wait_frame_event(ID3D12Device*, D3D12XBOX_FRAME_EVENT_TYPE type, UINT timeout,
                                       D3D12XBOX_WAIT_FRAME_OBJECT_LIST* list, D3D12XBOX_WAIT_FRAME_EVENT_FLAGS flags,
                                       D3D12XBOX_FRAME_PIPELINE_TOKEN* token) {
    return frame_wait(type, timeout, list, flags, token);
}
static HRESULT D3DAPI frame_statistics(ID3D12Device*, D3D12XBOX_FRAME_PIPELINE_TOKEN, D3D12XBOX_FRAME_STATISTICS_TYPE,
                                       UINT* count, D3D12XBOX_FRAME_STATISTICS*) {
    if (count) {
        *count = 0;
    }
    return S_FALSE;   // "no statistics yet"; the title uses them to trim latency, not to set its frame rate
}

void device_table_init() {
    XS_TODO_FILL(2, device_table, D3D12Device11_Function_Table);
    D3D12Device_Function_Table& d = *(D3D12Device_Function_Table*)&device_table;
    XS_SET(2, device_table, d.GetNodeCount, node_count);
    XS_SET(2, device_table, d.CreateCommandQueue, create_queue);
    XS_SET(2, device_table, d.CreateCommandAllocator, create_allocator);
    XS_SET(2, device_table, d.CreateGraphicsPipelineState, create_graphics_pipeline);
    XS_SET(2, device_table, d.CreateComputePipelineState, create_compute_pipeline);
    XS_SET(2, device_table, d.CreateCommandList, create_list);
    XS_SET(2, device_table, d.CheckFeatureSupport, check_feature);
    XS_SET(2, device_table, d.CreateDescriptorHeap, create_descriptor_heap);
    XS_SET(2, device_table, d.GetDescriptorHandleIncrementSize, descriptor_increment);
    XS_SET(2, device_table, d.CreateRootSignature, create_root_signature);
    XS_SET(2, device_table, d.CreateConstantBufferView, create_cbv);
    XS_SET(2, device_table, d.CreateShaderResourceView, create_srv);
    XS_SET(2, device_table, d.CreateUnorderedAccessView, create_uav);
    XS_SET(2, device_table, d.CreateRenderTargetView, create_rtv);
    XS_SET(2, device_table, d.CreateDepthStencilView, create_dsv);
    XS_SET(2, device_table, d.CreateSampler, create_sampler);
    XS_SET(2, device_table, d.CopyDescriptors, copy_descriptors);
    XS_SET(2, device_table, d.CopyDescriptorsSimple, copy_descriptors_simple);
    XS_SET(2, device_table, d.GetResourceAllocationInfo, allocation_info);
    XS_SET(2, device_table, d.CreateCommittedResource, create_committed);
    XS_SET(2, device_table, d.GetCustomHeapProperties, custom_heap_properties);
    XS_SET(2, device_table, d.MakeResident, make_resident);
    XS_SET(2, device_table, d.Evict, evict);
    XS_SET(2, device_table, d.CreateFence, create_fence);
    XS_SET(2, device_table, d.GetDeviceRemovedReason, removed_reason);
    XS_SET(2, device_table, d.GetCopyableFootprints, copyable_footprints);
    XS_SET(2, device_table, d.SetStablePowerState, stable_power);
    XS_SET(2, device_table, d.GetAdapterLuid, adapter_luid);
    XS_SET(2, device_table, d.CreatePlacedResourceX, create_placed_x);
    XS_SET(2, device_table, d.CreateCommandQueueX, create_queue_x);
    XS_SET(2, device_table, d.DeserializeGraphicsPipelineStateX, deserialize_graphics);
    XS_SET(2, device_table, d.DeserializeComputePipelineStateX, deserialize_compute);
    XS_SET(2, device_table, ((D3D12Device8_Function_Table*)&device_table)->GetResourceAllocationInfo2, allocation_info2);
    XS_SET(2, device_table, d.CreateSamplerX, create_sampler_x);
    XS_SET(2, device_table, ((D3D12Device2_Function_Table*)&device_table)->CreatePipelineState, create_pipeline_stream);
    XS_SET(2, device_table, d.CreateQueryHeap, create_query_heap);
    XS_SET(2, device_table, d.CreateCommandSignature, create_command_signature);
    XS_SET(2, device_table, d.CreatePlacedRawShaderResourceViewX, create_raw_srv);
    XS_SET(2, device_table, d.CreatePlacedRawUnorderedAccessViewX, create_raw_uav);
    XS_SET(2, device_table, ((D3D12Device10_Function_Table*)&device_table)->CreateCommittedResource3, create_committed3);
    XS_SET(2, device_table, device_table.CreatePlacedResourceX1, create_placed_x1);
    XS_SET(2, device_table, d.SetDriverHintX, driver_hint);
    XS_SET(2, device_table, d.SetHangCallbacksX, hang_callbacks);
    XS_SET(2, device_table, d.SetDebugFlagsX, set_debug_flags);
    XS_SET(2, device_table, d.SetDebugCallbackX, set_debug_callback);
    XS_SET(2, device_table, d.EnableManualGraphicsTLBInvalidationX, manual_tlb);
    XS_SET(2, device_table, d.CreateGraphicsPipelineStateX, create_graphics_pipeline_x);
    XS_SET(2, device_table, d.CreateComputePipelineStateX, create_compute_pipeline_x);
    XS_SET(2, device_table, d.GetGpuHardwareConfigurationX, hardware_configuration);
    XS_SET(2, device_table, d.SetGpuMemoryPriorityX, memory_priority);
    XS_SET(2, device_table, d.CreateCommandListX, create_list_x);
    XS_SET(2, device_table, d.RegisterPagePoolX, register_page_pool);
    XS_SET(2, device_table, d.UnregisterPagePoolX, unregister_page_pool);
    XS_SET(2, device_table, d.CreateCommittedResourceX, create_committed_x);
    XS_SET(2, device_table, d.SetFrameIntervalX, set_frame_interval);
    XS_SET(2, device_table, d.ScheduleFrameEventX, schedule_frame_event);
    XS_SET(2, device_table, d.WaitFrameEventX, wait_frame_event);
    XS_SET(2, device_table, d.GetFrameStatisticsX, frame_statistics);
    XS_SET(2, device_table, d.CreateDerivedGraphicsPipelineStateX, create_derived);
}

}  // namespace xs
