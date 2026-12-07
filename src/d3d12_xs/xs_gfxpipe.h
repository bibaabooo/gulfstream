// d3d12_xs: what xs_pipeline.cpp and xs_gfxpipe.cpp share (the pipeline builders' common steps). Needs xs.h first.
//
// xs_pipeline.cpp: every way the title makes a pipeline, the builder pool's common steps (record, finish, the host
// pipeline through the persistent cache, verdicts) and the frame-time report.
// xs_gfxpipe.cpp: the offline graphics pipelines (DeserializeGraphicsPipelineStateX, and pipelines derived from them)
// as host pipelines: vertex + pixel, or mesh + pixel, from the translator's reader of the console's state packet and
// stage code; and the list's mesh draws (DispatchMesh, DispatchMeshX).
#pragma once
#include "xs_pcache.h"

#include <new>
#include <vector>

namespace xs {

uint64_t gfxpipe_traced_key(const Pipeline* p);
// eitaint: adds the buffer UAVs `reflection` (an xs::Reflection) writes to `t` and marks it known (xs.h TaintWrites).
void taint_writes_note(TaintWrites* t, const void* reflection);

// A pipeline-state stream for the host: { kind, value } pairs, each aligned like a pointer.
template <class T> struct alignas(void*) StreamSub {
    UINT kind;
    T value;
};
struct StreamWriter {
    alignas(8) uint8_t bytes[1024];
    size_t size = 0;
    template <class T> T* put(UINT kind, const T& value) {
        if (size + sizeof(StreamSub<T>) > sizeof bytes) {
            return nullptr;
        }
        StreamSub<T>* sub = new (bytes + size) StreamSub<T>{kind, value};
        size += sizeof(StreamSub<T>);
        return &sub->value;
    }
};

// xs_pipeline.cpp
const char* pixel_depth_override(const D3D12XBOX_PIXEL_SHADER_OPTIONS_DESC&);
void pipeline_verdicts_init();
Pipeline* pipeline_record(bool compute, void* build, bool reuse_cached_replay = false);
// Publishes a built pipeline: real with `h`, else a stand-in with `verdict` (0: "the host refused the pipeline").
void pipeline_finish(Pipeline* p, host::ID3D12PipelineState* h, uint16_t verdict);
constexpr HRESULT kCachedReplay = MAKE_HRESULT(SEVERITY_SUCCESS, FACILITY_ITF, 0x626);
void pipeline_finish_cached_replay(Pipeline* p);
// The host pipeline for `stream`, named `name`, from the persistent cache or compiled; sets p->pso and p->h.
HRESULT pipeline_host(Pipeline* p, const host::D3D12_PIPELINE_STATE_STREAM_DESC* stream, const pcache::Name& name,
                      const RootSignature* root, bool compute);
// xs_compile.cpp: the same without holding a builder: a pipeline the cache can load is loaded here and now; one that
// needs the driver's compiler is queued for the compile threads (XL_PIPELINE_COMPILES of them), so that a compile of
// tens of seconds never holds a builder. `done` runs when the host pipeline is there or refused (on either thread);
// everything the stream points at must live until then. `note` describes it for the report of the slowest compiles.
void pipeline_host_async(Pipeline* p, const StreamWriter& stream, const pcache::Name& name, const RootSignature* root,
                         bool compute, const CompileNote& note, void (*done)(Pipeline* p, HRESULT hr, void* context),
                         void* context);
// Hands the pipeline to a builder on the pool and the title its interface.
HRESULT pipeline_hand_out(Pipeline* pipeline, void (*builder)(void*), REFIID iid, void** out);
RootSignature* pipeline_root_ref(ID3D12RootSignature* root);
uint16_t pipeline_heap_check(uint8_t program_flags, const RootSignature* root);
bool pipeline_rect_gs();   // XL_RECT_GS=0 turns the rectangles' geometry stage off (negative control)
uint16_t pipeline_verdict_no_root();
uint16_t pipeline_verdict_host_refused();
uint16_t pipeline_verdict_rect_gs();
// Console topology type -> host type; `rect`: rectangles (completed by a geometry stage); `quad`: quads (TODO).
host::D3D12_PRIMITIVE_TOPOLOGY_TYPE pipeline_topology(unsigned console_type, bool* rect, bool* quad);

// xs_gfxpipe.cpp
HRESULT gfxpipe_create(const D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE* state, REFIID iid, void** out,
                       bool reuse_cached_replay);
// A pipeline derived from an offline graphics pipeline (one with a `source`): its own host pipeline with the replaced
// state groups (shared with every pipeline of the same host description). False when `from` is not such a pipeline.
bool gfxpipe_derive(Pipeline* from, UINT count, const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC* descs, REFIID iid,
                    void** out, HRESULT* hr);
void gfxpipe_release(Pipeline* p);   // pipeline_destroy: the pipeline's source
// A translated program's bindings against the title's root signature (static samplers, immediate samplers, every root
// parameter it names and its kind): 0, or the verdict that keeps the pipeline a stand-in instead of a host refusal.
uint16_t gfxpipe_program_check(const xsb::Program* program, const RootSignature* root,
                               std::vector<ImmediateSampler>& samplers, Pipeline* compute = nullptr);
uint16_t gfxpipe_sampler_block(const RootSignature* root, const std::vector<ImmediateSampler>& samplers,
                               uint16_t* block, uint64_t key, bool compute = false);
void gfxpipe_log();

}  // namespace xs
