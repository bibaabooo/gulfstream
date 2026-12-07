// d3d12_xs: the persistent caches of the pipeline path (README "Persistent caches"). Only xs_pipeline.cpp,
// xs_resource.cpp and xs_core.cpp (the warm-up export) use this header; it needs xs.h first.
//
// Levels, each deduplicating what the one above cannot:
// 1. Programs: one translation per distinct console program (xs_translate.cpp; the translator's files by hash).
// 2. DXIL: identical host DXIL from different programs is one copy (xs_translate.cpp).
// 3. Root signatures: one host signature per distinct title blob (xs_resource.cpp).
// 4. Host pipelines (here): a host pipeline is NAMED by a 128-bit hash of its complete description (the derived root
//    signature's bytes, every stage's DXIL digest, every state field); identical descriptions are one host object in
//    the process ("intern"), and across processes one entry of the title's cache file. Derived console pipelines
//    share their base's (xs_pipeline.cpp).
// 5. The journal: what the title created (title-level inputs, content-addressed, in creation order), so that a
//    warm-up can build every pipeline before the game starts (xswarm.exe -> XsWarmPipelines).
#pragma once
#include <cstdint>

namespace xs {
namespace pcache {

struct Name {
    uint64_t a, b;
    bool operator==(const Name& o) const { return a == o.a && b == o.b; }
};
struct Pso;   // an interned host pipeline (opaque)

// Flags of a host pipeline (kept per cache entry).
enum : uint8_t {
    kStaticSamplers = 1,   // its root signature has static samplers (README: they are bound by creation order on NVIDIA)
    kCompute = 2,
};

// The title whose files these are (cache file and journal are named by its identity: the executable's file name and
// its PE header's link time stamp, image size and checksum). Default: the process's main module. The warm-up names
// the game's executable before anything is opened. False when the file cannot be read as an executable.
bool set_title(const wchar_t* exe_path);
uint64_t title_identity();

// The host pipeline for `stream` named `name`: the process's own when one with this name exists (waits while another
// builder makes it), else created from the cache file's blob, else compiled (and stored). One reference for the
// caller; release with pso_release. `how` says where it came from: 0 compiled, 1 cache file, 2 the process's own.
Pso* pso_acquire(const host::D3D12_PIPELINE_STATE_STREAM_DESC* stream, const Name& name, uint8_t flags, HRESULT* hr,
                 uint8_t* how);
host::ID3D12PipelineState* pso_host(const Pso* pso);
// True when pso_acquire(name) would not compile: the process has it built, or the cache file holds it. (Hook for the
// compile threads of xs_compile.cpp: a builder loads such a pipeline itself, everything else is compiled there.)
bool pso_known(const Name& name);
// Journal replay only. Marks an already persisted entry used without asking D3D12 to open it.
bool pso_keep_cached(const Name& name);
void pso_release(Pso* pso);
// Pipelines whose compile ran away (the host's compiler passed the hard limit of working memory and the compile was
// parked, xs_compile.cpp) in this or an earlier start: <cache file>.runaway.txt, one line each (name, what, how
// much). pso_acquire does not compile them again (kKnownCompilerOverBudget); delete the file (or a
// line) after a driver or translator change to try again. Kept per adapter and driver like the cache file.
constexpr HRESULT kKnownCompilerOverBudget = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x625);
bool runaway_known(const Name& name);
void runaway_add(const Name& name, const char* what);
uint64_t runaways_this_start();

// The cache file is written when the pool has run empty (and every 30 s while it is busy): the title's process is
// usually ended, not shut down. `force`: now (the warm-up's end). True when the file on disk holds every entry.
bool save(bool force);
void log();

// ---- the journal: what the title created, for a warm-up before the game starts --------------------------------------
// <cache>\xl_journal.<title>.bin, adapter-independent, append-only, content-addressed: BLOB records hold the title's
// bytes (programs, host bytecode) once each, ROOT records the title's root signature blobs in the order the title
// made them, pipeline records (made by the builders in xs_pipeline.cpp) refer to both by key. A record seen before
// (this start or any earlier one) costs one hash lookup and is not written again. Records are appended by the
// cache's saver thread (never on the title's thread); a record cut short by a crash is dropped at the next start.
// The title's pipelines are a fixed set, so the file stops growing once the title has made them all.
// Record types are only ever added (a reader skips types it does not know): 5 is the title's offline graphics
// pipeline as it was given (DeserializeGraphicsPipelineStateX: packet, metadata, seven stages), recorded before the
// module can build it so that the warm-up builds it once a builder exists.
enum : uint16_t { kRecordBlob = 1, kRecordRoot = 2, kRecordGraphics = 3, kRecordCompute = 4, kRecordOfflineGraphics = 5 };
Name blob_key(const void* data, size_t size);
inline Name root_key(uint64_t intern_key) { return Name{intern_key, 0x524f4f54ull}; }   // a ROOT record's name
// Adds a record (`key`: the record's name; for pipelines a hash of the payload) unless the journal has it. The payload
// is given in parts (copied). True when it was new.
bool journal_add(uint16_t type, const Name& key, const void* const* parts, const size_t* sizes, int count);
bool journal_has(const Name& key);
// Root signatures in the order the journal recorded them, before the title makes its first (`make` is the module's
// interning of one blob): the order static samplers are created in is then the same at every start and in the
// warm-up, so cached pipelines with static samplers are found (xs_pcache.cpp, "Static samplers"). Returns how many.
uint32_t journal_prime_roots(void (*make)(const void* blob, size_t size));
// The warm-up's walk over every record (file order); blobs are looked up by key. False when there is no journal.
bool journal_walk(void (*visit)(uint16_t type, const Name& key, const uint8_t* payload, size_t size, void* context),
                  void* context);
const uint8_t* journal_find(const Name& key, size_t* size);
void journal_flush();   // appends what is pending now (the saver does this every 2 s)
void journal_before_flush(void (*fn)());   // called at the start of every flush (the module adds its programs)
void journal_log();

// 128-bit names built from state and the host shader bytecode.
uint64_t hash64(const void* data, size_t size, uint64_t seed);
void fold(Name& n, uint64_t value);
void fold_bytes(Name& n, const void* data, size_t size);
void fold_shader(Name& n, const void* code, size_t size);
void fold_shader(Name& n, const Name& key, size_t size);   // a bytecode key already computed by blob_key()

// Tests only (pcache_test.exe): counters and the saver's back-off state.
struct TestCounters {
    uint64_t save_attempts, saves, save_failures, merged_from_disk, dropped, created, destroyed, file_entries;
    uint64_t next_save_in_ms;
    wchar_t path[400];   // the cache file
};
void test_counters(TestCounters* out);

}  // namespace pcache
}  // namespace xs
