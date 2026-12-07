// gulfstream: what the other modules may ask the memory module (xmem.dll) about title memory.
//
// The title's memory is of three sorts, and every address of it belongs to one "range" (one XMemVirtualAlloc
// reservation or allocation):
//   - private memory     host pages the title committed (its pools). The address itself is the memory.
//   - mapped pages       64 KiB physical pages (XMemAllocatePhysicalPages) shown in a reservation by
//                        XMemMapPhysicalPages. A page lives in a 2 MiB section ("chunk"); the layer has a view of
//                        every chunk of its own (the "window"), so a module reads or writes a page without caring
//                        where, or whether, the title's CPU sees it.
//   - aliases            what the GPU's page-mapping copies made: "address A shows what address B shows". Only a
//                        table entry; there is no CPU view at A. Read A through xl_mem_resolve.
//
// All calls are safe from any thread. The questions (xl_mem_query, xl_mem_resolve, xl_mem_hold and xl_mem_page_hold
// and their unholds, xl_mem_page_here, the journal, the counters) take no lock and make no system call: they read
// tables, and wait only for a writer of the range directory that is in the middle of its change (then on its lock).
// Two calls are mapping calls and take the 2 MiB lock stripe of what they change, like the title's own: xl_mem_alias
// into a mappable range the title's CPU reads (it maps views there, system calls under the stripe) and xl_mem_pin
// (it makes missing lazy views). Do not call them from inside an exception handler or with a lock of the title held.
//
// LIFETIMES. What xl_mem_query and xl_mem_resolve return is a snapshot: a window pointer (`here` of a page) and a
// `section` handle stay valid only as long as the title neither frees the page nor unmaps it; the title's threads
// do that whenever they like, also in the moment after the answer, so a module that READS OR WRITES through `here`
// or uses `section` takes the page with xl_mem_hold first and lets it go with xl_mem_unhold. Between the two the
// page and its 2 MiB chunk stay (the chunk's section is not closed, the page is not handed out again); if the
// title frees the page meanwhile, it is a "zombie": still readable through `here`, gone (XL_MEM_FREED in the
// journal) at the last unhold or unmap. Private memory (`here` == the address) lives as long as its range.
//
// Link with build\obj\xmem.lib (or GetProcAddress on xmem.dll); everything here is plain C.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef XL_MEM_BUILD
#define XL_MEM_API extern "C" __declspec(dllexport)
#else
#define XL_MEM_API extern "C" __declspec(dllimport)
#endif

// --- what kind of memory a range is (xl_mem_info.kind), from the XMEM flags and the protection the title passed.
enum : uint32_t {
    XL_MEM_GPU_READ      = 1u << 0,   // the console GPU may read it (PAGE_GRAPHICS_READONLY/READWRITE/EXECUTE*)
    XL_MEM_GPU_WRITE     = 1u << 1,   // the console GPU may write it (PAGE_GRAPHICS_READWRITE, EXECUTE_READWRITE)
    XL_MEM_GPU_EXECUTE   = 1u << 2,   // command-buffer memory (PAGE_GRAPHICS_EXECUTE*)
    XL_MEM_COHERENT      = 1u << 3,   // PAGE_GRAPHICS_COHERENT ("onion"): CPU reads it back cheaply, expect that
    XL_MEM_GPU_NOCACHE   = 1u << 4,   // PAGE_GRAPHICS_NOCACHE: fences, command buffers: the layer's own business
    XL_MEM_WRITE_COMBINE = 1u << 5,   // PAGE_WRITECOMBINE ("garlic"): the title's CPU only writes it, in streams
    XL_MEM_CPU_READ      = 1u << 6,   // the title's CPU may read
    XL_MEM_CPU_WRITE     = 1u << 7,   // the title's CPU may write
    XL_MEM_MAPPABLE      = 1u << 8,   // a reservation for XMemMapPhysicalPages (pages come and go)
    XL_MEM_LOW_4G        = 1u << 9,   // XMEM_GRAPHICS_32BIT_ADDRESS
    XL_MEM_PAGES_2M      = 1u << 10,  // asked for with 2 MiB pages
    XL_MEM_GRAPHICS      = 1u << 11,  // XMEM_GRAPHICS (in the console GPU's page tables)
    XL_MEM_GPU_OPTIMAL   = 1u << 12,  // XMEM_GPU_OPTIMAL_BANDWIDTH_*: the title wants the GPU's fast memory
    XL_MEM_WATCHED       = 1u << 13,  // private memory with the host's write watch on (GetWriteWatch works)
    XL_MEM_PROVIDED      = 1u << 14,  // private memory that a backing provider gave (see xl_mem_set_backing)
    XL_MEM_LARGE_PAGES   = 1u << 15,  // private memory in host large pages
    XL_MEM_BAR           = 1u << 16,  // with XL_MEM_PROVIDED: video memory the CPU reaches through the BAR (a mapped
                                      // GPU upload heap). Writes run at ~20 GiB/s, READS at ~0.09 GiB/s: a module that
                                      // must read such bytes copies them out on the GPU first; never read it on the CPU
};

// --- what is at one address (xl_mem_info.state)
enum : uint32_t {
    XL_MEM_AT_NOTHING = 0,   // inside a range, but nothing is there (not mapped; or an alias that was cleared)
    XL_MEM_AT_PRIVATE = 1,   // private memory of the range (committed or not: the host knows)
    XL_MEM_AT_PAGE    = 2,   // a physical page, and the title's CPU has (or will have on first touch) a view of it
    XL_MEM_AT_ALIAS   = 3,   // a physical page or private memory shown by a GPU page-mapping copy: no CPU view
};

struct xl_mem_info {
    void*    range_base;      // the range the address belongs to
    size_t   range_size;
    uint64_t xmem_flags;      // as the title passed them
    uint32_t protect;         // as the title passed it: host protection + the console's GPU bits
    uint32_t kind;            // XL_MEM_* bits
    uint32_t page_size;       // 4096, 65536 or 2 MiB: what the title asked for
    uint32_t state;           // XL_MEM_AT_*
    uint32_t page;            // XL_MEM_AT_PAGE/ALIAS of a physical page: its index (64 KiB units); else ~0u
    uint32_t page_offset;     // offset of the address inside its 64 KiB page
    void*    here;            // where the layer reads/writes these bytes without faulting on a missing view:
                              // the window for pages, the address itself for private memory, null for nothing
    void*    section;         // HANDLE of the 2 MiB section holding the page (pages only), else null
    uint64_t section_offset;  // offset of the address' byte in that section
    uint64_t range_changes;   // how often mappings of this range changed (compare with a remembered value)
    uint32_t cls;             // xl_mem_class of the range: decided when it was allocated, never changed
    uint32_t range_id;        // small number (1..), stable for the range's life, reused after it: index for other tables
    void*    range_section;   // HANDLE of the ONE section behind the whole range (a SHARED_* pool backed by a
                              // section, design X1), else null. The range is one view of it, at offset 0
    uint64_t range_section_offset;   // of the address in range_section (= address - range_base)
    uint32_t home;            // pages (state PAGE or ALIAS of a page): the HOME their bytes are stored in (a page group or
                              // a range home, xl_mem_home below), 0 if the page lives in a 2 MiB chunk of its own;
                              // 0 for anything else. A snapshot like `here`
    uint32_t gpu_access;      // effective GPU read/write bits at this address, including copied GPU mappings
    uint64_t home_offset;     // of the address' byte in that home (its section and its view)
};

// --- the class of a range (design D1, docs\unified-memory-design.md): what the title said at XMemVirtualAlloc,
// sorted into what the layer does with it. The first matching rule wins:
//   not graphics: mappable -> CPU_PAGED, else CPU;
//   graphics and mappable: PAGED_SHARED up to 512 MiB, else PAGED_MIRRORED (mappable comes first: the title's
//     174 MiB GPU-written buffer piece carries an execute bit, and it is page-mapped memory, not command memory);
//   GPU not cached or an execute bit: LAYER (fences, command memory);
//   committed with CPU access: SHARED_WC if write-combined, else SHARED_CACHED; committed without: GPU_ONLY;
//   reserved only: with CPU access SHARED_* as committed later; without: ALIAS (table entries only).
enum xl_mem_class : uint32_t {
    XL_MEM_CLASS_CPU            = 0,  // RAM only
    XL_MEM_CLASS_CPU_PAGED      = 1,  // mappable, not graphics: pages come and go, the GPU never sees this range
    XL_MEM_CLASS_LAYER          = 2,  // fence and command memory: the layer reads and writes it, no GPU image
    XL_MEM_CLASS_SHARED_CACHED  = 3,  // committed graphics pool the CPU reads: one section (X1), pinned by the graphics module
    XL_MEM_CLASS_SHARED_WC      = 4,  // committed write-combined graphics pool: as 3 (or, later, provided video memory)
    XL_MEM_CLASS_PAGED_SHARED   = 5,  // small mappable graphics range (pages still live in chunks until design X3)
    XL_MEM_CLASS_PAGED_MIRRORED = 6,  // large mappable graphics range: pages in chunks, the GPU gets mirror tiles
    XL_MEM_CLASS_ALIAS          = 7,  // graphics range without CPU access: table entries only (xl_mem_alias)
    XL_MEM_CLASS_GPU_ONLY       = 8,  // committed graphics memory the CPU may not touch (host read-write for the layer)
    XL_MEM_CLASS_COUNT          = 9,
};
XL_MEM_API const char* xl_mem_class_name(uint32_t cls);   // "SHARED_WC" ...; "?" for anything else

// What is at `address`? False if the address is in no range of the title's XMem memory. `here` and `section` of a
// page are a snapshot (see LIFETIMES above): use xl_mem_hold to work with them.
XL_MEM_API bool xl_mem_query(const void* address, xl_mem_info* info);

// Holds the physical page that `address` shows (state XL_MEM_AT_PAGE, or XL_MEM_AT_ALIAS of a page) and fills
// `info` as xl_mem_query does. True: the page is held, and info->here, info->section and info->section_offset stay
// valid until xl_mem_unhold(info->page), whatever the title does meanwhile (it may unmap the address, map something
// else there, release the range, free the page: a freed page is a zombie until the unhold). The bytes behind
// `here` are the page's; the TITLE'S ADDRESS may show another page a moment later (compare info->range_changes or
// read the journal to see that). Exactly one xl_mem_unhold per successful hold, from any thread.
// False: nothing is held, and info->here and info->section are null (a pointer nobody holds is not handed out; ask
// xl_mem_query for the snapshot). The rest of info is filled as xl_mem_query fills it when the address is title
// memory (state says what is there: private memory or an alias of it has no page to hold, nothing is mapped, or an
// alias names a page the title freed that is shown nowhere: XL_MEM_AT_NOTHING); else info is zeroed (range_base
// null, page ~0u). Cost: two lock-free lookups and one atomic increment; holds are counted (xl_mem_stats.holds_now).
// An unhold without its hold is refused (logged, counted in the log line) when no hold is out at all or the page
// has no reference left; one that takes the reference of somebody else's hold or mapping cannot be told apart.
XL_MEM_API bool xl_mem_hold(const void* address, xl_mem_info* info);
XL_MEM_API void xl_mem_unhold(uint32_t page);

// A 4/8-byte title queue write. Capture its physical pages at submission, publish
// through their held windows at fence completion, then return the holds outside queue locks.
struct xl_mem_word {
    void* dest[2];
    uint32_t page[2];
    uint8_t first, size;
};
XL_MEM_API void xl_mem_word_begin(void* address, uint8_t size, xl_mem_word* target);
XL_MEM_API bool xl_mem_word_store(const xl_mem_word* target, void* title_address, uint64_t value);
XL_MEM_API void xl_mem_word_end(const xl_mem_word* target);

// The same by page NUMBER, as XMemAllocatePhysicalPages returned it (DirectStorage page lists name pages so; they
// have no title address). xl_mem_page_hold: the page's 64 KiB in the window, held as by xl_mem_hold (a page the
// title frees meanwhile is a zombie until the unhold, its chunk stays); null if the number names no page the title
// holds (never allocated, or freed and shown nowhere). One xl_mem_page_unhold(number) per successful hold.
// xl_mem_page_here: the same pointer WITHOUT a hold, null if the page is not allocated now: a snapshot, valid only
// while the title keeps the page (see LIFETIMES); a module that writes the page uses the hold pair instead.
XL_MEM_API void* xl_mem_page_hold(uintptr_t number);
XL_MEM_API void xl_mem_page_unhold(uintptr_t number);
XL_MEM_API void* xl_mem_page_here(uintptr_t number);

// A stretch of title memory as the layer can read it: `here` for `bytes` bytes. Contiguous title addresses become
// several spans where their pages are not neighbours in the window. A snapshot like xl_mem_query: the window
// pointers of pages are only safe to use while the title keeps those pages (hold each page to be sure).
struct xl_mem_span {
    void*  here;      // null: nothing there (unmapped) for `bytes` bytes
    size_t bytes;
};
// Translates [address, address + bytes) into at most `max` spans; returns how many were written (0: not title
// memory). `*done` (may be null) receives the bytes covered, which is less than `bytes` when `max` ran out.
XL_MEM_API size_t xl_mem_resolve(const void* address, size_t bytes, xl_mem_span* spans, size_t max, size_t* done);

// The console GPU's page-mapping copy: from now on `to` shows what `from` shows, for `pages` whole 64 KiB pages.
// Into a range without CPU access (the title's GPU-only reservations: the usual case) only the table of `to`'s
// range is written (4 bytes a page): no system call, no CPU view, no page table, no lock. Into a mappable range the
// title's CPU reads it is a mapping like XMemMapPhysicalPages (one view per page, under the stripe), as the console
// would show the page there to the CPU too. Entries that already show the same are no change: no journal entry.
// `from` null: `to` shows nothing. False if `to` is not in a range, or not on a 64 KiB boundary.
XL_MEM_API bool xl_mem_alias(void* to, const void* from, size_t pages);

// Makes sure the title's CPU views exist for [address, address + bytes) now: needed before a module hands a title
// address to the HOST KERNEL (ReadFile into title memory, ...) while lazy views are on (GULFSTREAM_XMEM_LAZY=1); with
// views made by the map calls it only checks. True only if every byte of the stretch is title memory that the
// title's CPU can read at this moment: mapped pages of a mappable range with CPU access (views made where missing),
// or committed, accessible private memory. False for anything else: not title memory, nothing mapped, a range
// without CPU access (GPU-only mappings and aliases have no view), uncommitted private memory.
// It HOLDS NOTHING: the title may unmap the stretch right after (as it may on the console under its own kernel
// call); keep the pages with xl_mem_hold if the module needs them to stay.
XL_MEM_API bool xl_mem_pin(const void* address, size_t bytes);

// --- tell-tales: what changed, without scanning.
// The journal is a HINT for caches, not a record to replay: every entry is written after its change is visible in
// the tables (a reader may see a change in xl_mem_query before its entry), entries of concurrent calls are in the
// order the calls took their numbers, which need not be the order of the changes themselves, and a writer that is
// stopped between taking its number and finishing its entry holds every reader at that entry (xl_mem_changes
// returns what came before and resumes there) until it finishes or is lapped (then `lost`). What it promises: a
// change made by a call that RETURNED before xl_mem_epoch() was read is in the journal from that epoch backwards
// (unless lost); so a reader that remembers the epoch, asks the tables, and later reads the journal from that
// epoch on misses nothing. Mapping calls write one entry per run of consecutive title addresses that changed the
// same way (units that did not change, were refused or failed and were put back are not in it).
enum : uint32_t {
    XL_MEM_MAPPED    = 1,   // pages were shown at `address` (XMemMapPhysicalPages...). count = 64 KiB pages; page =
                            // the first page if the run's pages are consecutive, else ~0u (ask xl_mem_query)
    XL_MEM_UNMAPPED  = 2,   // pages were taken away from `address`. count = 64 KiB pages
    XL_MEM_ALIASED   = 3,   // xl_mem_alias changed what `address` shows (page = first page of the source, or ~0u)
    XL_MEM_WRITTEN   = 4,   // a layer module wrote title memory itself (xl_mem_wrote). count = bytes
    XL_MEM_COMMITTED = 5,   // private memory appeared at `address`. count = 64 KiB pages
    XL_MEM_RELEASED  = 6,   // private memory or a whole range went away. count = 64 KiB pages
    XL_MEM_FREED     = 7,   // physical pages were given back, window pointers to them are dead: one entry per run of
                            // consecutive page indices (page = the first, count = pages); address = null. A page freed
                            // while mapped or held is in it when its last mapping or hold goes, not at the free.
    XL_MEM_PAGES_WRITTEN = 8,   // a layer module wrote physical pages by number (xl_mem_pages_wrote: DirectStorage
                                // page lists): one entry per run of consecutive page indices; address = null (whole
                                // pages), or from xl_mem_pages_wrote2 the run's byte extent: (uintptr_t)address =
                                // offset of the first byte in the run's first page | end of the last byte in its last
                                // page (1..65536) << 32
    XL_MEM_CPU_DIRTY = 9,   // X4 (design 15): the title's CPU (or a kernel call it made into its buffer) began to write a
                            // watched page (xl_mem_watch_add). address = the 64 KiB of the title's view written (or of
                            // the buffer announced), page = physical page index, count = 1. One entry per page per arm.
};
struct xl_mem_change {
    uint64_t sequence;   // position in the journal
    void*    address;    // title address (null for XL_MEM_FREED)
    uint32_t what;       // XL_MEM_MAPPED...
    uint32_t page;       // first physical page index of a run of consecutive pages, or ~0u
    uint64_t count;
};
// A number that goes up with every change recorded: unchanged since last asked = nothing to look at.
XL_MEM_API uint64_t xl_mem_epoch(void);
// Reads the changes from `*cursor` on (start a reader with *cursor = xl_mem_epoch(), or 0 for "from the start"),
// at most `max`; advances `*cursor`. `*lost` (may be null) is set when the reader was too slow and older changes
// were overwritten (the journal keeps the last 32768): then re-ask what it cares about with xl_mem_query.
XL_MEM_API size_t xl_mem_changes(uint64_t* cursor, xl_mem_change* out, size_t max, bool* lost);
// A layer module reports that it wrote title memory itself (DirectStorage data, a read-back): one journal entry.
XL_MEM_API void xl_mem_wrote(const void* address, size_t bytes);
// Address-based asynchronous writes must report the pages held when the operation began.
// piece is the index of the 64 KiB piece in the destination (first piece may be partial).
// The sorted list omits private pieces. Returns the count of pieces whose mapping changed.
struct xl_mem_held_piece { uint32_t piece, page; };
XL_MEM_API size_t xl_mem_held_wrote(const void* address, size_t bytes, const xl_mem_held_piece* held, size_t count);
// The same for pages named by number (whole or in part written): XL_MEM_PAGES_WRITTEN entries.
XL_MEM_API void xl_mem_pages_wrote(const uintptr_t* numbers, size_t count);
// Section 16 (S2): with the byte extent: `bytes` were written from `first_offset` in numbers[0] on (only the pages the
// extent touches are named). Exact extents let the graphics module mark stale only the textures whose bytes changed.
XL_MEM_API void xl_mem_pages_wrote2(const uintptr_t* numbers, size_t count, uint32_t first_offset, size_t bytes);
// Requests in flight per physical page (section 16, S2): xcrdapi adds +1 for the pages of a page-list destination at
// Submit and -1 when the request is done (after its xl_mem_pages_wrote2). The graphics module uploads a texture only
// when no request is pending on its pages: a texture written by several requests is read once.
XL_MEM_API void xl_mem_pages_pending(const uintptr_t* numbers, size_t count, int delta);
// A physical page's state: flags (section 16's meta bits, 0 until S4/S5) and the requests pending on it. False: no
// such page.
XL_MEM_API bool xl_mem_page_state(uint32_t page, uint32_t* flags, uint16_t* pending);
// xl_mem_page_state's flags (audit X4C #6): a layer module wrote the page (xl_mem_wrote, xl_mem_pages_wrote*) since it
// was last allocated: textures over it are streamed, not filled by the title's CPU.
enum : uint32_t { XL_MEM_PAGE_LAYER_WRITTEN = 1u };

// --- X4, the CPU write watch (docs/unified-memory-design.md 15): a one-shot watch by page protection, per 64 KiB, on
// the title's CPU views of physical pages. `pages` are physical page indices (number >> 4 minus the bias, as in
// xl_mem_change.page) the caller holds. add: each page's count + 1 and the page armed: when it returns, every title
// view of it is read-only (or made so before its address is published); the first write through any of them faults
// once, writes one XL_MEM_CPU_DIRTY entry and lifts that view; a second view of a written page lifts without an entry.
// Returns how many pages are fully watched (a view the title protected itself is never armed). end: count - 1; at 0
// every view gets the title's protection back. add / end commute; the count survives a free of the page. No lock of
// the caller may be held that a title thread needs (they make system calls). Counters: xl_mem_get_watch_stats.
XL_MEM_API size_t xl_mem_watch_add(const uint32_t* pages, size_t count);
XL_MEM_API void xl_mem_watch_end(const uint32_t* pages, size_t count);
XL_MEM_API uint64_t xl_mem_watch_hits(void);   // goes up with every armed -> written transition: one load
// Audit X4C (#6, #8). add2: flags XL_MEM_WATCH_URGENT: writes of these pages must be in the title's next submission (the
// graphics module's CPU-filled textures): their hits also go up xl_mem_watch_urgent_hits, the counter the submission
// path reads (a page stays urgent while any count is on it). end_some: as end, but a last end whose view's stripe a title
// thread holds is left undone instead of waited for: those pages are moved to the front of `pages` and their number
// returned (end them again later). Both raise the calling thread to THREAD_PRIORITY_HIGHEST while they hold stripes.
// note_busy: +1 / -1 around layer work that holds the address space's locks for long (a page group opened as a host
// heap): slow watch faults during it are counted apart.
enum : uint32_t { XL_MEM_WATCH_URGENT = 1u };
XL_MEM_API size_t xl_mem_watch_add2(const uint32_t* pages, size_t count, uint32_t flags);
XL_MEM_API size_t xl_mem_watch_end_some(uint32_t* pages, size_t count);
XL_MEM_API uint64_t xl_mem_watch_urgent_hits(void);
XL_MEM_API void xl_mem_note_busy(int delta);
#define XL_MEM_WATCH_HIST 20   // log2 buckets of microseconds: [0] < 1 us, [k] < 2^k us, [19] the rest
struct xl_mem_watch_stats {
    uint64_t pages_counted;        // pages with a count > 0 now
    uint64_t adds, ends, arms;     // pages passed to add and end; arms: adds that had to protect (not already armed)
    uint64_t views_protected;      // VirtualProtect to read-only by an armer
    uint64_t views_skipped;        // views an armer left alone: already read-only, not read-write for the title, gone
    uint64_t views_lifted;         // read-only views given their protection back by end
    uint64_t views_born_protected; // views mapped under an armed page, protected before their address was published
    uint64_t hits;                 // armed -> written (= XL_MEM_CPU_DIRTY entries)
    uint64_t secondary_faults;     // a write fault on a watched view of a page written already (lift only)
    uint64_t title_protect_hits;   // the title's VirtualProtect over a watched view (counted as a write)
    uint64_t title_protected_views;// views the title protected itself (never armed until they go)
    uint64_t kernel_write_hits;    // an NtReadFile* (any module) into a watched view: lifted before the call (D22)
    uint64_t kernel_pending;       // NtReadFile* calls over title pages that returned STATUS_PENDING: those pages are
                                   // never armed again (kPending; expected 0: the title streams through DirectStorage)
    uint64_t unwatchable_pages;    // add: pages not fully watched (a title-protected view, a refused protect)
    uint64_t protect_failed;       // VirtualProtect refused (logged a few times)
    uint64_t unbalanced_ends;      // end of a page whose count was 0 (a caller's mistake; nothing changes)
    uint64_t handler_faults;       // faults the handler resolved as watch faults
    uint64_t handler_ns_sum, handler_ns_max;
    uint64_t rev_entries;          // title views in the reverse map (one per 64 KiB of view)
    uint64_t rev_nodes;            // overflow nodes in use (pages shown at 2+ addresses)
    // after the audit of X4 (findings in the scratch folder audit-x4)
    uint64_t kernel_calls;         // NtReadFile* calls whose buffer showed title pages (their interval was marked)
    uint64_t kernel_pieces;        // 64 KiB pieces counted in flight by them
    uint64_t kernel_done_dirty;    // ends of a kernel write over a counted page: one CPU_DIRTY entry each (#1/#2)
    uint64_t flight_skips;         // views an armer left alone because a kernel write was in flight over the page
    uint64_t flight_stuck;         // kernel-write counts that stay (at their maximum, or no memory for the list)
    uint64_t born_refused;         // views born under an armed page whose protection the host refused (#4)
    uint64_t views_cut;            // view lists cut short for lack of memory (#4)
    uint64_t arm_backoffs;         // arms that left a view alone because its stripe stayed taken (#5)
    uint64_t arming_waits;         // sleeps on a page's kArming (WaitOnAddress, #6)
    uint64_t stripe_waits;         // faults in title ranges that waited > 20 us from the handler's entry to the stripe (#11)
    uint64_t stripe_wait_ns;       // ... and how long in all
    uint64_t lift_retries;         // handler lifts the host refused and that were tried again (#7)
    uint64_t lift_given_up;        // ... given up after 8 tries: the fault went to the title
    uint64_t freed_disarmed;       // pages freed while armed: kArmed cleared at the free (#3)
    // after the audit of X4 C1/C2 (audit-x4c): urgent hits (#6), the priority ceiling and ends left for later (#8 (a),
    // (b)), and where watch faults spend their time (#8 (e)): the handler's wait for its stripe (t1, from its entry), its
    // lift (t2), an armer's exclusive hold of a stripe; the worst of each with the paying thread's priority; faults with
    // t1 or t2 above 1 ms, and those while a page group was being opened (xl_mem_note_busy)
    uint64_t urgent_hits, ceiling_raises, end_busy;
    uint64_t hist_stripe[XL_MEM_WATCH_HIST], hist_lift[XL_MEM_WATCH_HIST], hist_hold[XL_MEM_WATCH_HIST];
    uint64_t stripe_worst_ns, lift_worst_ns, hold_worst_ns;
    int32_t stripe_worst_prio, lift_worst_prio, hold_worst_prio;
    uint64_t slow_faults, slow_faults_busy;
};
XL_MEM_API void xl_mem_get_watch_stats(xl_mem_watch_stats* out);

// --- backing provider: lets the D3D12 module give the memory for a kind of title allocation (e.g. a mapped
// GPU-upload heap for write-combined graphics pools, so that the host GPU reads what the title writes, no copy).
// Asked for every XMemVirtualAlloc that reserves and commits GRAPHICS memory in one call with no address given.
// allocate returns null to decline (then the memory is ordinary host pages). The address it returns must obey
// the title's limits passed in `lowest`/`highest`, must be 64 KiB aligned, and must stay until release.
struct xl_mem_backing {
    void* (*allocate)(void* context, size_t bytes, uint64_t xmem_flags, uint32_t protect, uint32_t kind,
                      uintptr_t lowest, uintptr_t highest);
    void (*release)(void* context, void* base, size_t bytes);
    void* context;
};
XL_MEM_API void xl_mem_set_backing(const xl_mem_backing* provider);

// Second version (design D5 / 11.1, step B): the provider also sees the class, is handed the address xmem's own rules
// picked for the range (`at`: free when the call is made, inside [lowest, highest], not across a multiple of 4 GiB) and
// says what it gave in `*provided` (XL_MEM_PROVIDED_* bits). Asked for every committed graphics allocation with no
// address given (the same calls as above); returning null declines (then xmem backs the range itself: a section for
// SHARED_* pools). The provider may return another address than `at`, inside [lowest, highest], 64 KiB aligned.
// What xmem does with provided memory: never reads it (BAR), never decommits or protects it on the host (the title's
// decommits, commits and protection changes are book-keeping, as in a pinned section pool), releases it through
// `release` after XL_MEM_RANGE_RELEASING. kind gets XL_MEM_PROVIDED (and XL_MEM_BAR for XL_MEM_PROVIDED_BAR).
// When both versions are set, this one is asked.
enum : uint32_t { XL_MEM_PROVIDED_BAR = 1, XL_MEM_PROVIDED_NO_DECOMMIT = 2, XL_MEM_PROVIDED_NO_PROTECT = 4 };
struct xl_mem_backing2 {
    void* (*allocate)(void* context, size_t bytes, uint64_t xmem_flags, uint32_t protect, uint32_t kind, uint32_t cls,
                      void* at, uintptr_t lowest, uintptr_t highest, uint32_t* provided);   // null: declined
    void (*release)(void* context, void* base, size_t bytes);
    void* context;
};
XL_MEM_API void xl_mem_set_backing2(const xl_mem_backing2* provider);   // null: off

// --- counters (all since start unless named "now").
struct xl_mem_stats {
    uint64_t physical_pages_now, physical_pages_peak;   // allocated 64 KiB pages
    uint64_t physical_chunks_now;                       // 2 MiB sections alive (their commit: chunks * 2 MiB)
    uint64_t physical_pages_held;                       // free pages inside live chunks (committed, reusable)
    uint64_t physical_pages_zombie;                     // freed by the title while still mapped
    uint64_t private_bytes_now;                         // committed by XMemVirtualAlloc in private ranges
    uint64_t views_now;                                 // host views of title mappings
    uint64_t map_calls, map_pages, unmap_pages, replace_pages, same_pages, lazy_pages;
    uint64_t host_map, host_unmap, host_split;          // system calls made for them
    uint64_t host_ns;                                   // time inside those system calls
    uint64_t alias_calls, alias_pages;
    uint64_t fault_waits, fault_materialized;           // the exception handler: waited out a remap; made a lazy view
    uint64_t ranges_now;
    uint64_t table_bytes;                               // our own book-keeping that is committed and in use
    uint64_t table_bytes_cached;                        // tables of released ranges, committed, kept for reuse
    uint64_t journal_sequence;
    uint64_t holds_now, hold_calls;                     // xl_mem_hold: held now (0 when every hold was let go)
    uint64_t groups_now, groups_made, group_failures;   // page groups (homes of batches); failures: tried again at half
                                                        // the size down to 256 MiB, then single chunks
    uint64_t range_homes_now, pages_homed;              // range homes of PAGED_SHARED ranges; pages stored there now
    uint64_t adopted, adopt_refused;                    // pages that got a range home at their first mapping; mapped into
                                                        // a range home's range when not fresh (stay where they are)
    uint64_t map_events;                                // mapping events delivered (xl_mem_on_map)
    uint64_t title_protect_uncached;                    // the title's VirtualProtect calls with PAGE_NOCACHE or
                                                        // PAGE_WRITECOMBINE (passed on without them)
    uint64_t group_splits;                              // refused page groups tried again at half the size
    uint64_t group_no_home;                             // page groups not tried: every home id taken (single chunks)
};
XL_MEM_API void xl_mem_get_stats(xl_mem_stats* out);

// --- ranges come and go (design 11.1): the graphics module pins pools, makes slabs, and must let go BEFORE the
// memory is gone. The callback runs on the thread that reserves or releases, outside every lock of this module:
//   XL_MEM_RANGE_CREATED    after the range took effect (it is in xl_mem_query already)
//   XL_MEM_RANGE_SPLIT      the same for a piece of a placeholder the title cut (MEM_REPLACE_PLACEHOLDER)
//   XL_MEM_RANGE_RELEASING  the range has left the directory (xl_mem_query no longer finds it) and its memory is
//                           still there; it goes when the callback returns. The callee lets go of everything it holds
//                           of the range first (invariant I3) and must not call a mapping function for it.
// One callback (the graphics module's); null switches it off. A range that existed before the callback was set is
// found with xl_mem_ranges. Callback and context are one pair; changing or switching it off returns once every
// callback of the old registration running on OTHER threads has returned (one on the calling thread, i.e. a call
// from inside the callback, is not waited for). The rules for the callee: docs\unified-memory-design.md 14.3 (in
// RELEASING do not call xl_mem_set_pinned(false), the pin goes by itself; work for the range that CREATED posted to a
// worker must be cancelled or waited for in RELEASING).
enum : uint32_t { XL_MEM_RANGE_CREATED = 1, XL_MEM_RANGE_RELEASING = 2, XL_MEM_RANGE_SPLIT = 3 };
struct xl_mem_range {
    void* base;
    size_t size;
    uint64_t xmem_flags;
    uint32_t protect, kind, cls, range_id, page_size;
    uint32_t provided;       // XL_MEM_PROVIDED in kind: a backing provider's memory
    void* range_section;     // the one section behind the range (SHARED_* pools), else null
};
typedef void (*xl_mem_range_event)(void* context, uint32_t what, const xl_mem_range* range);
XL_MEM_API void xl_mem_on_range(xl_mem_range_event callback, void* context);
XL_MEM_API size_t xl_mem_ranges(xl_mem_range* out, size_t max);   // the ranges that exist now (all, if out is null)

// --- homes (docs\unified-memory-design.md 14.5): sections whose bytes are the storage of physical pages, each with
// ONE view of this module's, so that the graphics module can open the view as one host heap (OpenExistingHeapFromAddress
// on `view`, never from `section`) and see every page stored there in place:
//   XL_MEM_HOME_GROUP  consecutive pages from one XMemAllocatePhysicalPages call (calls of 16 MiB and more; at most
//                      1 GiB a group, a larger call gets several, the last one holding the remainder; a refused group
//                      is tried again at half the size down to 256 MiB, then single chunks: home 0). Pages the title
//                      maps in consecutive number order are consecutive bytes here.
//   XL_MEM_HOME_RANGE  the pages a PAGED_SHARED range shows, stored by ADDRESS: one section for the title's whole
//                      placeholder (`title_base`, `size`); the page shown at address a is at a - title_base, if it was
//                      fresh when it was mapped there (xl_mem_info.home says where each page really is).
// Events, on the thread that makes or frees the memory, outside every lock of this module (the contract of the range
// events, CONTRACT.md, holds for them too): CREATED once the section and view exist and before any page is stored
// there; RELEASING when the last page stored there went (groups: XMemFreePhysicalPages or the unmap that ended a
// zombie; range homes: also the release of their last range), BEFORE the view is unmapped: the callee lets go of its
// heap over it and returns when the GPU no longer uses it. The id can be reused once RELEASING returned.
enum : uint32_t { XL_MEM_HOME_CREATED = 1, XL_MEM_HOME_RELEASING = 2 };
enum : uint32_t { XL_MEM_HOME_GROUP = 1, XL_MEM_HOME_RANGE = 2 };
struct xl_mem_home {
    uint32_t id, kind;
    void* view;          // this module's view of the whole section: what a host heap is opened over
    size_t size;
    void* section;       // HANDLE (for reference; never open a heap FROM it: CONTRIBUTING.md)
    void* title_base;    // XL_MEM_HOME_RANGE: the title address slot 0 stands for; else null
};
typedef void (*xl_mem_home_event)(void* context, uint32_t what, const xl_mem_home* home);
XL_MEM_API void xl_mem_on_home(xl_mem_home_event callback, void* context);
XL_MEM_API size_t xl_mem_homes(xl_mem_home* out, size_t max);        // the homes that exist now (all, if out is null)
XL_MEM_API bool xl_mem_home_get(uint32_t id, xl_mem_home* out);      // false: no home with that id now
// D30: map only the specified aligned bytes of a live group. The view owns a
// section reference of its own. Close the D3D12 buffer and heap before unmapping.
// Keep the fallback after P1 exceeded its latency target and a remap dispatch
// with address-only root views faulted. Re-enable after the root span is safe.
inline constexpr bool xl_mem_run_heaps_validated = false;
XL_MEM_API void* xl_mem_run_view(uint32_t home, uint64_t offset, uint64_t bytes);
XL_MEM_API bool xl_mem_run_unview(void* view);

// --- mapping events: after a call changed what addresses of a range the GPU sees (classes PAGED_SHARED,
// PAGED_MIRRORED, ALIAS: XMemMapPhysicalPages[Scatter], an unmap by VirtualFree(MEM_DECOMMIT), xl_mem_alias), once per
// run of consecutive changed addresses, on the calling thread, after the change took effect and outside every lock of
// this module. The callee asks xl_mem_query what is there now (it may already be newer than this event: a later event
// for the same addresses follows). Called for the title's own mapping calls: keep it short. Same pairing and switching
// off as xl_mem_on_range.
typedef void (*xl_mem_map_event)(void* context, void* address, size_t pages, uint32_t range_id);
XL_MEM_API void xl_mem_on_map(xl_mem_map_event callback, void* context);

// The graphics module opened a host heap over the WHOLE range at `base` (pinned = true) or closed it again. Only a
// range backed by one section can be pinned (the host refuses decommits and protection changes in pinned private
// memory; measured): false for anything else. While pinned, decommits of the title there are book-keeping (they are
// in a section range anyway) and the range is never freed without XL_MEM_RANGE_RELEASING first. The pin ends with the
// range by itself; unpinning a range that is gone (or never was) returns false without a log line.
// The graphics module opens a pinned pool as a host heap over its view (OpenExistingHeapFromAddress), inside which the
// host refuses VirtualProtect (error 87). So the title's protection changes in a pinned pool (its VirtualProtect
// import, pointed into this module, and the protection of XMemVirtualAlloc(MEM_COMMIT) in any section range) are
// book-keeping too: recorded per 4 KiB, answered with success, reported by XMemVirtualQuery; the host's view keeps the
// range's protection, so the layer and the title's CPU can still read and write there. (The title's executable imports
// no VirtualProtect; its DLLs are not patched.)
XL_MEM_API bool xl_mem_set_pinned(void* base, size_t bytes, bool pinned);

// --- the title's partition and the system's commit (design D13). The title may hold at most title_limit bytes
// (committed memory of its ranges + physical pages it has not freed + blocks of the default allocator's heaps):
// 13,312 MiB (Series X), 8,572 MiB (GULFSTREAM_CONSOLE=series-s), GULFSTREAM_TITLE_MB overrides. Above it the calls answer
// as the console does: fewer pages than asked, or a failed commit. The partition is the ONLY limit the layer puts on
// the title: inside it a request fails only if the host itself fails it (logged with the system's commit numbers).
// A governor thread of this module reads the system's commit headroom 4 times a second, and the video memory budget
// once the graphics module named its adapter (xl_mem_set_adapter); below 6 GiB of headroom the pressure level is 1,
// below 3 GiB it is 2: the layer gives its own spare memory back (the graphics module through xl_mem_on_pressure);
// the title's requests are never refused for it (the title has no fallback for a refused allocation).
struct xl_mem_budget {
    uint64_t title_limit, title_now, title_peak;     // bytes the title holds, as above
    uint64_t pages_allocated, pages_bound;           // numbers the title holds / numbers that have storage (incl. zombies)
    uint64_t refused_calls, refused_bytes;           // answered "less" or "no" because of the partition
    uint64_t pinned_bytes;                           // set by xl_mem_set_pinned
    uint64_t reported[8];                            // xl_mem_report_commit by kind
    uint64_t system_commit_limit, system_commit_now; // as last read by the governor (0 before its first look)
    uint64_t process_commit;                         // this process' private commit, same moment
    uint64_t vram_budget, vram_usage, vram_limit;    // local video memory: OS budget, this process' use, budget - 1 GiB
    uint64_t vram_nonlocal_usage;                    // this process' non-local use (pinned RAM shows here)
    uint32_t pressure;                               // 0 fine, 1 short, 2 critical
    uint32_t governor_ticks;                         // how often the governor has looked (0: not started yet)
};
XL_MEM_API void xl_mem_get_budget(xl_mem_budget* out);
enum : uint32_t { XL_COMMIT_VRAM_HEAPS = 0, XL_COMMIT_STAGING = 1, XL_COMMIT_READBACK = 2, XL_COMMIT_METADATA = 3 };
// The graphics module reports every heap it creates or releases (bytes of system commit it costs), so that the
// report shows the whole sum (every byte of a video memory heap is charged to system commit too: L6).
XL_MEM_API void xl_mem_report_commit(uint32_t kind, int64_t delta_bytes);
// Called from the governor thread only, when the level changes. `want_bytes`: how much commit to give back.
// Callback and context are kept as one pair (a callback never sees the other registration's context). Changing or
// switching it off (null) returns once a callback of the old registration that is running has returned (one that
// runs on the calling thread itself, i.e. a callback that switches itself off, is not waited for).
typedef void (*xl_mem_pressure)(void* context, uint32_t level, uint64_t want_bytes);
XL_MEM_API void xl_mem_on_pressure(xl_mem_pressure callback, void* context);
// The adapter whose video memory the governor reads (its LUID, as DXGI gives it). Until it is called this module
// touches no DXGI at all and the vram fields stay 0 (loading DXGI from the governor while the process ends lost the
// exit report: audit 3 #6). GULFSTREAM_XMEM_VRAM=0: no DXGI even then.
XL_MEM_API void xl_mem_set_adapter(uint32_t luid_low, int32_t luid_high);

// --- the ledger (design D16, src\common\xl_ledger.h): every kind of thing this module holds, by home and class.
// xl_mem_ledger copies the rows (at most `max`; returns how many there are). The governor prints the differences to
// the baseline every XL_LEDGER_SECONDS (30; 0: never) and the rows in full at exit, with the census of the title's
// ranges (class, flags, protection, page size, home: count, reserved and committed bytes).
struct xl_ledger_row;
XL_MEM_API size_t xl_mem_ledger(xl_ledger_row* out, size_t max);
// Takes the baseline the periodic lines are measured against; the graphics module calls it when the title's device
// set-up is done (until then the baseline is empty).
XL_MEM_API void xl_mem_ledger_baseline(void);
// For a clean end (the harness, after it gave everything back): "LEAK xmem <kind> <objects> <bytes>" for every
// title-driven row that is not 0; returns how many.
XL_MEM_API size_t xl_mem_ledger_leaks(void);
// The audit (design D16): identities between what the tables show and what the counters say (views found by walking
// the range tables = views, bound pages = chunk slots in use, ranges and commit by class = the ledger, the title's
// bytes = its parts). Returns the number of mismatches (each logged); retried while the tables keep changing, and
// reported as skipped (0) if they never stand still. XL_MEM_AUDIT=1: the governor runs it every 30 s.
XL_MEM_API size_t xl_mem_audit(void);
// The report now: the ledger in full, the census, the budget (what the exit report prints).
XL_MEM_API void xl_mem_report(const char* why);

// --- for the harness only (xmem_test): the next `count` host calls of the kind fail as the host would fail them,
// so that the roll-back of a half-done mapping can be tested. Not for modules. Inert (one log line) unless the
// process has GULFSTREAM_XMEM_TEST=1 in its environment: the shipping module stays the one the harness tests.
enum : uint32_t {
    XL_MEM_TEST_FAIL_MAP = 1,   // MapViewOfFile3 of a title view (ERROR_COMMITMENT_LIMIT)
    XL_MEM_TEST_FAIL_CUT = 2,   // cutting a unit's placeholder out of a larger one (then the view cannot be made)
    XL_MEM_TEST_PRESSURE = 3,   // count = the governor's pressure level + 1 from its next look on (0: measured again)
    XL_MEM_TEST_SKEW     = 4,   // the audit sees `count` views more than there are (0: off): a real mismatch to find
    XL_MEM_TEST_FAIL_UNMAP = 5, // while count is not 0, every unmap of a pool's or a home's view fails with error 87 (as
                                // while a host heap is still opened over it): zombie views (audit gpumem #4)
    XL_MEM_TEST_FAIL_PROTECT = 6, // the next `count` VirtualProtect calls of the write watch on title views fail (87)
    XL_MEM_TEST_PAUSE_MAP = 7,  // the next mapping call that gets to its `count`-th unit stops after it (those units show
                                // their new pages, the rest the old ones, no mapping event yet: a title thread preempted
                                // inside the call) until count 0 is injected, or 10 s; D30 in xmem_vram_test
    XL_MEM_TEST_FAIL_GROUP = 8, // the next `count` page-group sections are refused (ERROR_COMMITMENT_LIMIT): the halving
                                // of a refused group (xl_mem_stats.group_splits)
};
XL_MEM_API void xl_mem_test_inject(uint32_t what, uint32_t count);
