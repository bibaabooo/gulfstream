// d3d12_xs: the seam to the shader translator (src\shader, linked as build\obj\xshader.lib).
//
// The translator's header needs the HOST's d3d12.h at global scope (xs_rootsig.h), while every other file of this
// module has the console's header there. So exactly one translation unit (xs_translate.cpp) sees the translator, and
// the rest of the module talks to it through this header, which names no Direct3D type.
//
// What it does (README "Pipelines from translated shaders"):
// - Programs: one record per distinct title program (a container, or an offline pipeline's code + metadata + packet),
//   found by its key, translated ONCE (xs::translate / xs::translate_offline through the on-disk cache) and kept for
//   the process. Every pipeline that uses the program shares the record and its host bytecode.
// - A pool of worker threads (below normal priority) on which pipelines are built: the title's loader thread only
//   records what it asked for and returns.
// - Root signatures: the host one is DERIVED from the title's (xs::derive_host_root_signature: same parameters,
//   order, types and table layouts; registers and spaces by the binding rule).
// - Verdicts: why a program or a pipeline is not real, interned, counted, logged.
// - The geometry stage that completes the console's rectangles (topology type RECT), generated per vertex-output
//   signature and compiled once, off the frame.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace xs { struct Reflection; }

namespace xsb {

enum : uint8_t { kPending = 0, kReady = 1, kRefused = 2 };
// Program flags (from the translator's reflection)
enum : uint8_t {
    kGlobalWindow = 128,
    kQuadModel = 1,      // shader model 6.6: helper lanes, quad reads (the profile is in the DXIL already)
    kResourceHeap = 2,   // ResourceDescriptorHeap[]: the root signature needs CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
    kSamplerHeap = 4,    // SamplerDescriptorHeap[]: ... SAMPLER_HEAP_DIRECTLY_INDEXED
    kKills = 8,          // discard (early depth off)
    kWritesDepth = 16,
    kFromCache = 32,     // the translation was a file read
    kWaveModel = 64,     // compute: one host thread per native wave (slow path; counted)
};

// One word per used slice of a root table. An empty word terminates the array.
struct TypedViewWord {
    uint64_t floats = 0, uints = 0, twins = 0, uavs = 0, volumes = 0;
    uint64_t float_stores = 0, packed_atomics = 0, r32_texels = 0;
    // volume twins whose stored words carry evidence (Binding::volume_evidence, translator 111): served without the exact
    // packing proof when the bound view's class is the evidence's class (xs_list.cpp typed_views_ok)
    uint64_t volume_floats = 0, volume_uints = 0;
    uint32_t parameter = 0, first = 0, first_bit = 32, first_format_bit = 32;
    uint32_t first_unorm8_bit = 32;   // the 8-bit UNORM selectors of its volumes (translator 114, vol32); 32: none
    uint8_t band = 0;   // the stage band of `twins` (twin_band): one word never mixes two stages' twin numberings
    uint64_t packed_slots() const { return twins & volumes; }
    uint64_t slots() const { return floats | uints | twins | float_stores; }
};
uint8_t conversion_gaps(const xs::Reflection& reflection);
bool add_typed_views(std::vector<TypedViewWord>& words, const xs::Reflection& reflection);
// Checks that every channel-class twin of `reflection` (one stage) gets its bit from `words` (as typed_views_ok packs
// it: first_bit + rank in its word); counts them. Null: consistent; else the verdict text.
const char* check_twins(const std::vector<TypedViewWord>& words, const xs::Reflection& reflection, uint32_t* count);
struct Program {
    SRWLOCK lock;                  // held by the one thread that translates it
    std::atomic<uint8_t> state;    // kPending until translated
    uint8_t flags;
    uint8_t stage;                 // the module's Stage
    uint8_t offline;
    uint16_t verdict;              // why refused (0 when ready)
    uint32_t size;                 // host DXIL bytes
    const uint8_t* dxil;
    uint8_t* input;                // the title's bytes, copied at creation; freed once translated
    uint32_t input_size, code_size, meta_size;
    uint8_t key[16];
    void* reflection;              // the translator's reflection (bindings), for diagnostics
    std::vector<TypedViewWord> typed_views;
    bool channel_classes, typed_unresolved;
    uint8_t conversion_gaps;
};

// Starts the pool and finds the cache folder (XL_SHADER_CACHE, default C:\gulfstream-work\xl-scratch\shader-cache).
void start();
void set_shader_adapter(uint32_t vendor, uint32_t device, uint64_t umd);
void start_batch();   // journal replay, before any pipeline or root can start the interactive pool
void log_compile_profile();
const wchar_t* cache_dir();
uint32_t translator_version();   // xs::kTranslatorVersion

// Finds or makes the record of a program (copies the title's bytes the first time; translates nothing).
Program* program_container(uint8_t stage, const void* bytes, size_t size);
Program* program_offline(const void* code, size_t code_size, const void* meta, size_t meta_size, const void* packet,
                         size_t packet_size);
// Translates the program if no one has yet (blocking: called on pool threads). True when it is ready.
bool resolve(Program* program);
// A ready compute program's thread-group size as the title wrote it (the translator's reflection); false: unknown.
bool program_threads(const Program* program, uint32_t out[3]);

// The pool. Jobs run in submission order on any of its threads.
void submit(void (*job)(void*), void* arg);
// First binds are served in submission order ahead of background builders (xs_gfxpipe.cpp).
void submit_urgent(void (*job)(void*), void* arg);
uint32_t jobs_waiting();
// Called (on a pool thread) whenever the queue has run empty: the module persists its pipeline library then.
void on_idle(void (*callback)());
// Called once per program, on the pool thread that translates it first, while the title's bytes are still held
// (Program::input): the pipeline journal records them (xs_pipeline.cpp).
void set_program_hook(void (*hook)(const Program* program));
// Every program made since the last call whose bytes are still held, to `fn` (the journal's saver: programs no
// builder has translated yet are recorded too).
void drain_new_programs(void (*fn)(const Program* program));
// Host DXIL kept once per distinct module (by digest, or by all bytes when there is none; bytes compared on a hit).
const uint8_t* intern_dxil(const uint8_t* bytes, size_t size);
// Milliseconds since the process was created; when the pool got its first job and when it last ran empty.
uint64_t ms_since_start();
void pool_times(uint64_t* first_submit_ms, uint64_t* last_idle_ms);

// Verdicts: interned reasons. 0 is "real". Counts are pipelines (counted by the module) and programs (here).
uint16_t verdict(const char* text, uint64_t compute_program = 0);
void verdict_pipeline(uint16_t verdict, int delta);
const char* verdict_text(uint16_t verdict);
void log_verdicts();

// The host root signature for a title root signature given as the host's serialised blob (what our serialiser made
// for the title). Returns the host's ID3D12RootSignature (as void*) or null with a verdict. `pc_flags` gets the
// title's own D3D12_ROOT_SIGNATURE_FLAGS (heap indexing is checked against them).
// `host_key` gets a hash of the derived signature's serialised bytes (part of host pipelines' names), `static_samplers`
// the number of the title's static samplers.
void* derive_root_signature(void* host_device, void* serialize_versioned, void* create_versioned_deserializer,
                            const void* blob, size_t size, uint64_t key, uint32_t* pc_flags, uint16_t* verdict_out,
                            uint64_t* host_key = nullptr, uint32_t* static_samplers = nullptr,
                            uint8_t* sampler_param = nullptr, uint8_t* global_param = nullptr,
                            uint8_t* class_param = nullptr, uint8_t* far_param = nullptr);
// XL_ROOT_FAR (translator 132, xs_translate.cpp root_far_mode): how root SRVs past their bind's room are served. The
// Options::root_far the device's translations use (0 off, 1 graphics, 2 every stage) follows from it.
enum class RootFarMode : uint8_t { Off, Graphics, All, Direct, Always };
RootFarMode root_far_mode();
uint8_t root_far_option();
// A host D3D12_SAMPLER_DESC (out) from the console's four hardware sampler words (Binding::sampler_words).
void sampler_from_words(const uint32_t words[4], bool comparison, void* host_sampler_desc);

// Diagnostics: a program's bindings and a root signature's layout (by RootSignature::key) as text.
void describe_program(const Program* program, char* out, size_t size);
void describe_root_signature(uint64_t key, char* out, size_t size);

// The geometry stage completing rectangles behind the vertex program `vs_dxil` (its output signature is the GS's
// input and output). Compiled once per distinct output signature; null with a verdict when it cannot be made.
const uint8_t* rect_geometry(const void* vs_dxil, size_t vs_size, uint32_t* size, uint16_t* verdict_out);

}  // namespace xsb
