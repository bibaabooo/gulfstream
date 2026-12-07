# Unified memory on two memories: the design for xmem.dll and d3d12_xs.dll

Status: design for review, 2026-11-29. Steps 0 and 1 of the build order (12.3) are implemented in `xmem.dll`
(branch `mem2`); section 14 says what they deliver, what was decided while building them, and what step 2 needs.
Author: the memory design task.
Scope: how the layer splits the console title's one memory between this PC's system RAM and VRAM.
Readers: the engineers of `src\xmem` and `src\d3d12_xs`. Section 12 lists every probe run and how to repeat it.

Conventions: **D** = decision, **I** = invariant (must hold at all times; each has a counter or an audit that
proves it), **F** = fact measured on this PC, **M** = measurement that can falsify a decision, **L** = limit of the
host that the design cannot remove. Sizes are binary (MiB, GiB). "Page" = 64 KiB console page; "tile" = 64 KiB
D3D12 tile; "chunk" = xmem's 2 MiB section; "image" = what the host GPU has for some title bytes.

---

## 1. The answer in one page

1. **Bytes have one home; the GPU has images.** Every title byte lives in exactly one place (its *home*):
   system RAM for everything the title's CPU can address, VRAM only for things that exist only on the host
   (host textures, mirror tiles) and, as a measured option, for the write-combined pool. What the host GPU
   needs of RAM-homed bytes is an *image*, of exactly one of three kinds, fixed by the class of the range:
   - **in place** (zero copies): the RAM is pinned once as a host heap and seen through one host buffer;
   - **mirror tile** (one 64 KiB copy per change): a VRAM tile mapped into a host reserved buffer at the
     title's GPU address;
   - **texture** (one de-tiling upload per change): a host texture in VRAM.
2. **The class comes from the title's words** at allocation time: XMEM flags, protection bits, mappable or
   not, size, the driver's object type through the allocator hooks, and (for images) the description the
   title passes to `CreatePlacedResourceX` and the page-mapping calls. Nothing is classified by observing
   frames.
3. **What changed is told, not searched**: the journal (mapped, aliased, written by the layer), plus one-shot
   write protection on pages that have an image (2.9 us per first write, F10). No per-frame scan, no
   per-frame copy of anything that did not change.
4. **Zero-copy where the host has it**: all committed graphics pools (4.6 GiB in this title) and the 185 MiB
   graphics range below 4 GiB (the title's 174 MiB GPU-written buffer and descriptor storage). One copy
   where it has not: memory mapped page by page that the GPU must see contiguously, and all textures.
5. **GPU address = CPU address + a constant per range.** The driver chooses host GPU addresses, so equality
   is impossible (L1); a constant per pool and per 4 GiB of page-mapped address space is what the host gives
   (F5). Translation is one or two table reads at bind time: 0.5 ns typical, 1.6 ns worst (F12). Shaders and
   descriptors never contain addresses on the host.
6. **One owner of VRAM bytes** (`xs::vram`), limit = OS budget minus 1 GiB, few large heaps, suballocation,
   no host object committed on its own; every VRAM byte also costs one byte of system commit (F7), so the
   same owner reports to xmem's commit governor.
7. **No title thread waits for memory work inside a frame.** Uploads, tile mappings, heap creation, eviction
   and releases run on workers and on a queue of the layer. When a submitted list needs an image that is
   still being made, the *GPU queue* waits on a fence (`ID3D12CommandQueue::Wait`), the title's thread does
   not.
8. **The console's partition is enforced**: xmem refuses memory above the console's title size (13,312 MiB
   Series X, 8,572 MiB Series S), so the title's own streaming budget works as on the console and both of
   our budgets are bounded by construction (I7, I8).

Expected totals for the Series X profile (to be replaced by counters once the title streams): RAM commit of
the title at most 13.3 GiB, of which 4.8 GiB pinned for the GPU; VRAM 9 to 12 GiB of a 14.2 GiB limit; system
commit about 22 to 26 GiB including the 1:1 commit of VRAM. The previous layer's 30 GB private were the same
two terms plus copies; the copies go, the 1:1 commit of VRAM cannot (L6).

---

## 2. Facts measured for this design

RTX 5080 16 GB, driver 32.0.16.2114, Agility SDK 1.620 (SDK version 620), Windows build 26300, 9800X3D.
Programs: `xl-scratch\memdesign\probe.exe <test>` and `micro.exe` (section 12). Other agents were using the
machine; repeat runs differed by up to about 30 %. Facts of the two module READMEs are cited as [xmem] and [d3d].

| # | Fact | Numbers |
|---|---|---|
| F1 | Capabilities | tiled resources tier 4, resource heap tier 2, binding tier 3, **GPU upload heaps supported**, tight alignment tier 1, GPU address bits 40 per resource / 44 per process. Local budget 15,209 MiB of 15,977 dedicated, available for reservation 7,732 MiB, non-local budget 46,004 MiB. `QueryVideoMemoryInfo` 0.6 us |
| F2 | System | commit limit 67,124 MiB (20,612 in use by the rest of the system when measured), physical 63,156 MiB |
| F3 | GPU upload heap (VRAM the CPU maps through the resizable BAR) | CPU write 20.9 GiB/s (plain or non-temporal copy), **CPU read 88 MiB/s**, 256-byte writes 0.013 us, first touch 0.12 us per 64 KiB (a section view: 10 us [xmem]). GPU reads CPU writes and CPU reads GPU writes with no copy. Create 3.5 ms per 256 MiB, **`Map` 0.25 to 0.30 ms per MiB** (2,252 MiB: 513 to 592 ms), release 0.17 ms/MiB. Local usage and process commit rise by the heap size at creation. 14,336 MiB could be created and mapped; from about 9.7 GiB on the working set grew by each further heap's size |
| F3a | Its CPU address | chosen by the host: by default above 2^40 (0x150..., 0x1F5...). With all free address space outside [4 GiB, 128 GiB) reserved during the *first* `Map` (52 regions, 1.3 ms to block, 4 ms to release) a 2,252 MiB heap mapped at 0x1E80000000. A mapping keeps its address for the heap's life. (In that one run `CreateHeap` took 3.96 s instead of 27 to 48 ms: to re-measure, M3) |
| F3b | What can be placed on it | buffers with `ALLOW_UNORDERED_ACCESS`: yes. Textures: BC7, 4K RGBA16F render target, D32S8 depth, UAV texture, 3D: yes; 4x MSAA: refused on a heap of 64 KiB alignment (4 MiB-aligned heap not tried). Texture `Map(pointer)` refused; `Map(null)` + `WriteToSubresource` works: 1 MiB in 53 us. 200 clears / 200 full copies of a 4K RGBA16F target: 3.70 / 10.8 ms there, 3.71 / 16.1 ms on a default heap |
| F3c | Ordinary heaps | an `UPLOAD` heap is video memory on this driver (local usage +256 MiB per 256 MiB); a `READBACK` heap is system RAM (non-local +256, working set +256) |
| F4 | Tile mappings onto a GPU upload heap | work: the GPU reads through a reserved buffer what the CPU writes through the BAR, also after later writes. (Onto a heap opened over a section: device removed [d3d]) |
| F5 | Large reserved buffers | 24 GiB and 128 GiB: created in 0.2 / 0.75 ms, no memory. **Tiles from index 65,536 on (beyond 4 GiB) do not take mappings** (reads give 0, writes are lost; seen on 8 and 24 GiB buffers); a 4 GiB buffer works to its last tile. 1,000 GiB: one is created, a second removes the device |
| F6 | `UpdateTileMappings` | one tile per call: 105 to 115 us p50, 230 to 300 us p99, 1.3 to 10.9 ms worst; batched: 0.7 to 2.8 us per tile on the caller (256 scattered tiles in one call: 180 to 220 us). The queue is busy 0.46 to 1.3 ms after one call; 4,096 single calls leave 13 ms of queue work, 199 whole-texture calls (342 tiles each) 34 ms. `NO_HAZARD`: no gain. Null mapping 91 to 140 us. `CopyTileMappings` 24 to 28 us. **Aliasing works**: two tiles of one or of two reserved buffers on one heap tile show the same bytes, a placed buffer over that heap tile too. `CreateReservedResource` (BC7 4096x4096, 13 mips): 28 us p50, 350 us p99; 342 tiles of 256x256 texels, 5 standard mips, 8 packed into 1 tile |
| F7 | Creating and releasing | `CreateHeap` default: 64 MiB 1.1 ms, 256 MiB 3.6 ms, 1 GiB 10 to 13 ms; release 0.3 to 5 ms. **Placed texture 4.4 us p50, 53 us p99; release 0.7 us.** Committed texture 310 us p50, 1.4 ms p99; release 160 us. SRV 0.07 us; `CopyDescriptorsSimple` 0.52 us per entry. `Evict`/`MakeResident` return in 3 to 37 us (the work is deferred). Tight alignment: BC7 64x64 with 7 mips is 7,680 bytes at 512-byte alignment instead of 65,536 at 64 KiB. **A 1 GiB default heap adds 1,026 MiB of process commit** and no working set |
| F8 | Transfers | title RAM (buffer over a section heap) to VRAM **26.7 GiB/s**, same on a copy queue; VRAM to readback or to title RAM 26.5 GiB/s; VRAM to VRAM 358 GiB/s. Submit and wait for one copy out of title RAM: 64 KiB 61 us p50 (332 p99), 1 MiB 99 us, 16 MiB 654 us. BC7 4096x4096 mip 0 (16 MiB): 0.19 ms from VRAM staging, 0.65 ms straight from a buffer over title RAM (`CopyTextureRegion` from it works) |
| F9 | Pinning | opening a heap over memory makes all of it resident and locked and counts it as non-local usage: 1,024 untouched 2 MiB sections: working set +2,056 MiB, non-local +2,048 MiB; 388 us p50 per 2 MiB section, release 252 us. `OpenExistingHeapFromAddress`: about 190 us/MiB (1 GiB 179 to 235 ms, 2,252 MiB 428 ms); **afterwards `VirtualProtect` and `MEM_DECOMMIT` inside fail (error 87)**. `OpenExistingHeapFromFileMapping`: 1 GiB 79 ms, 2 GiB 170 ms, 3 GiB 586 ms, **4 GiB refused**; the CPU's own view of such a section **can** still be protected and unmapped. One buffer with `ALLOW_UNORDERED_ACCESS` over an address-opened heap: created |
| F10 | Catching a first write | protect one 64 KiB page of a section view 1.65 us (1,024 pages in one call: 0.49 us each); first write = fault + handler lifting the protection 2.9 us; copy of one page into GPU upload staging 2.9 us |
| F11 | Host descriptor heap | at most **1,000,000** shader-visible CBV/SRV/UAV entries (1,000,001 refused); 12.5 ms to create; 30.5 MiB of VRAM; 32 bytes per entry |
| F12 | CPU micro costs | title address to host address: 0.5 ns (binds that stay in a region, one-entry cache), 1.3 to 1.6 ns (every bind elsewhere, two loads), 0.24 ns with one constant per 4 GiB. Re-ordering 64 KiB blocks by a table out of cached RAM: 8.4 to 14.4 GiB/s on one core (upper bound of a de-tiling pass) |
| F13 | P2, Address1 over adjacent section views | Address1 and CROSS_ADAPTER/UAV placement succeeded over a single 256 KiB view. The six-page assembled range returned `E_INVALIDARG` with debug error 1088 because it spanned multiple virtual allocations. All five assembled views and both canonical views unmapped. Execution, swapped-view readback and the 24 MiB timing comparison were blocked at heap creation. Zero event 153 resets. |
| F14 | P1, reserved-buffer tiles on address-opened heaps | The two 128 KiB RAM heaps opened with flags `0x421`. `UpdateTileMappings` refused the cross-adapter shared heap with debug error 493 and removed the D3D12 device with `DXGI_ERROR_INVALID_CALL` before list submission. Nominal and swapped runs both exited 2 with zero event 153 resets. The swapped run stopped before its exit-3 readback check. |

From the module READMEs: map one page 2.2 to 2.4 us, unmap 2.9 us, alias 0.002 us/page, lazy views 0.2 us
[xmem]; a buffer over a section heap is the same memory as the CPU view; ordinary textures cannot be placed
there (E_INVALIDARG) [d3d].

### What the host makes impossible (stated once, referred to below)

- **L1** A host GPU address cannot be chosen. Equality of GPU and CPU address is not available; a constant
  difference per host resource is.
- **L2** A pinned RAM heap follows the order of one virtual allocation (F13), and tiles cannot be mapped onto
  address-opened cross-adapter shared heaps (F14). A range the title assembles from scattered pages is
  therefore either backed contiguously by xmem (D6) or copied (D7).
- **L3** VRAM cannot be shown to the CPU at an address of the title's choice: a GPU upload heap maps once,
  where the host puts it (steerable only by blocking address space, F3a), and reads back at 88 MiB/s.
  A physical page that the title maps at its own addresses cannot have its home in VRAM.
- **L4** Console texture bytes cannot be sampled in place (tiled layouts; refused placement). One upload each.
- **L5** Pinned private memory cannot be decommitted or protected (F9); sections cannot give back single
  pages [xmem]; AWE and large pages need a privilege this account lacks [xmem].
- **L6** Every byte of a VRAM heap is charged to system commit (F7).
- **L7** Reserved buffers work only up to 4 GiB each on this driver (F5); a shader-visible heap holds
  1,000,000 descriptors (F11).
- **L8** "Coherent" for memory that has a mirror tile exists only at the points where the title can lawfully
  look: its own fences (D7.4).
- **L9** The console's hypervisor is not present and not needed: what it gives the title is the partition
  size, the page numbers and the two sets of page tables (CPU, GPU). Those are imitated: sections 3, 5, 8.

---

## 3. Classes of title memory and their homes (question 1)

### 3.1 The title's words

Protection bits (values as the title passes them): 0x400 write-combined; 0x800 / 0x1000 / 0x2000 GPU no
access / read / read-write; 0x4000, 0x8000, 0x10000 GPU execute variants; 0x20000 coherent; 0x40000 GPU not
cached. XMEM flags: 0x1 CPU, 0x3 graphics, 0x7 graphics below 4 GiB, 0x20 mappable, 0x80 to 0x380 bandwidth
class. Through the allocator hooks the device module additionally passes the driver's request as the
console's driver does (allocator id 128; memory types 1, 3, 6, 10, 12 seen; object types 1 command buffer,
2 writeback, 3 ring, 4 resource, 5 dynamic resource, 19 presentable, 22 tiled resource, 23/24 low-4-GiB
cached / write-combined).

**D1. The class of a range is computed once, in `XMemVirtualAlloc`, by this table, stored in the range
(`xl_mem_info.cls`) and never changed.** The first matching row wins.

| Class | The title says | In this title | Home | GPU image | Copies |
|---|---|---|---|---|---|
| `CPU` | `XMEM_CPU`, not mappable; all Win32 heaps | 20 MiB pool, heaps | RAM, private | none | 0 |
| `CPU_PAGED` | mappable, not graphics | 24 GiB reservation (0x21 / 0x4) | RAM: chunks, one 64 KiB view per mapping | none of its own; its pages get images through aliases | 0 |
| `LAYER` | graphics with GPU-not-cached or an execute bit; driver object types 1, 2, 3 | fence memory (64 KiB, 0x283 / 0x42404), command memory | RAM, private | none: the layer itself reads and writes it; the host GPU never does | 0 |
| `SHARED_WC` | graphics, committed, write-combined, GPU read or read-write | 2.2 GiB (0x283 / 0x2404) | step A: RAM, one section, pinned (D4). Step B, if M1 to M3 hold: VRAM, a mapped GPU upload heap (D5) | in place | 0 |
| `SHARED_CACHED` | graphics, committed, not write-combined, GPU read or read-write | 1.2 + 0.6 + 0.6 GiB (0x183 / 0x22004) | RAM, one section each, pinned (D4) | in place | 0 |
| `PAGED_SHARED` | graphics, mappable, CPU access, whole reservation at most 512 MiB | 185 MiB below 4 GiB in five pieces: descriptor storage and the 174 MiB buffer at 0x80B00000 | RAM, **one section for the whole reservation**, pinned; pages mapped there move in (D6) | in place | 0 (one 64 KiB copy when a page with contents moves in or out) |
| `PAGED_MIRRORED` | graphics, mappable, CPU access, larger than 512 MiB | none known | RAM: chunks | mirror tiles (D7) | 1 per change |
| `ALIAS` | graphics, reserved, no CPU access (0x1 with 0x800), not mappable | 24 GiB reservation (0x3 / 0x801) | none: address space and table entries only; the bytes are the aliased pages' | per placed resource: texture (D8) or mirror tiles (D7) | 1 per change |
| `GPU_ONLY` | graphics, GPU access, CPU no access, committed | none known | address space only; no commit | host resources only | 0 |

Physical pages (`XMemAllocatePhysicalPages`) are not a class: a page is a number whose storage is bound when
it is first mapped (D6.2): a slot of a chunk, or a slot of a `PAGED_SHARED` section.

The bandwidth flags (0x280 "GPU optimal required" on the 2.2 GiB pool and on the 11,360 pages allocated at
device creation; 0x180 "standard preferred" on the cached pools) are kept as a hint only: they order nothing
on the host, but they are the title saying "this is for the GPU", and the counters report images per
bandwidth class so that the two console pools (10 GiB + 3.5 GiB) can be compared with the VRAM / RAM split.

### 3.2 Resources the title puts on that memory

**D2. What kind of image a stretch of title memory has is decided by the description the title gives when it
creates a resource there** (`CreatePlacedResourceX`, a committed resource whose address its allocator gave,
`CreateHeap` + placed), never by use:

| Resource (from the description) | Image | Where the image lives |
|---|---|---|
| buffer, any flags, in a `SHARED_*` or `PAGED_SHARED` range | none of its own: a record (address, size); binds translate the address | the range's region (in place) |
| buffer in an `ALIAS` or `PAGED_MIRRORED` range | mirror tiles for its pages | VRAM tile pool |
| texture the GPU writes (render target, depth, unordered access), anywhere | host texture; the title bytes under it are never read or written by the layer | VRAM render-target heaps (in step B optionally at the same offset of the pool's heap, D5.3) |
| texture the CPU or DirectStorage fills (no such flags) | host texture + upload (D8) | VRAM texture heaps |
| address bound with no resource over it (vertex, index, constant, root view by address) | as a buffer of that range | region or mirror tiles (made on first bind, D7.3) |
| upload / readback committed buffers of the title | range of the block's one buffer, as built [d3d] | VRAM (upload, F3c) / RAM (readback) |

### 3.3 When a page changes class

A page never changes its home because of how it is used. It is *shown* in ranges of several classes at once;
the standard case is: mapped in the `CPU_PAGED` reservation (the CPU and DirectStorage write it), aliased
into the `ALIAS` reservation (the GPU reads it).

**D3. Rules for a page shown in more than one range.**
1. Home stays RAM (L3). The alias is a table entry (0 system calls [xmem]).
2. The image belongs to the *GPU address*, and is keyed by the *physical page*: two GPU addresses showing
   one page share one mirror tile (F6: aliasing works), two placed textures over the same pages are two host
   textures.
3. The image is made when it is first needed and all its inputs are there (D7.3, D8.2), refreshed when the
   journal or a write watch says the page changed, dropped when the last GPU address showing the page goes
   (`ClearPageMappingsX`, a new mapping over it, release of the range) or when the page is freed.
4. While a page has an image, its CPU views are write-watched (one-shot, D9). Reads never fault.
5. A page that moves into a `PAGED_SHARED` range moves its *storage* (D6); every other view and alias of it
   follows.

**I1.** At any moment each title byte has exactly one home, and each (GPU address, page) pair at most one
image. Audit: walk of ranges and image tables against the counters (section 7).
**I2.** No image is refreshed without a journal entry or a watch hit naming its page; the counter
`image_refresh_without_cause` stays 0.

---

## 4. Ranges the GPU sees in place

**D4. RAM-homed graphics pools are sections, pinned whole, once, at allocation.**
1. xmem backs a committed graphics range of class `SHARED_*` with **one page-file section and one view**
   instead of private pages (change X1). Reason: a section opened as a heap leaves the CPU view protectable
   (F9), private memory does not; one section = one host heap = one region, so no title buffer can straddle
   two host buffers. Sections up to 3 GiB open (F9); a larger pool is refused by the provider and falls back
   to private memory with a log line (none exists in this title).
2. The graphics module opens it with `OpenExistingHeapFromFileMapping` and places **one** host buffer over
   all of it, with `ALLOW_CROSS_ADAPTER | ALLOW_UNORDERED_ACCESS`. That is the *region*: `host address =
   title address + delta`. Cost, once: about 80 to 190 us/MiB (F9), i.e. 0.4 to 0.9 s for 4.6 GiB, on a
   worker started by the range event (11.1); the first bind into a region not yet open waits on its latch
   (start-up only; counted).
3. The pool is then resident and locked: 4.6 GiB of RAM, reported as non-local video memory. That is the
   price of zero copies and is inside the title's partition (I7).
4. Decommit and protection changes of the title inside a pinned range are **book-keeping only** in xmem
   (L5): the journal records them, the memory stays. The console does not zero committed memory, so a later
   commit needs nothing.
5. The pools exist **before the device** (the title allocates them right after
   `D3D12ConfigureVirtualMemoryX`). So that call starts the host device and registers the range event; if
   the device module is loaded later, it enumerates existing ranges (`xl_mem_ranges`).

**D5. Step B, behind `XL_WC_POOL=vram`, default off until M1 to M3 are measured: the write-combined pool's
home is VRAM.**
1. The backing provider answers the allocation with a mapped GPU upload heap of the pool's size: the title's
   CPU writes go straight into VRAM at 21 GiB/s (F3), the GPU reads them at VRAM speed, nothing is pinned in
   RAM, and one buffer over the heap is the region. This is the nearest thing to the console's memory the
   host has. The address is steered into the title's graphics range by reserving the free address space
   outside [4 GiB, 128 GiB) for the duration of the first `Map` (F3a); if the result is outside, the
   provider declines and step A applies.
2. Cost: `Map` 0.5 to 0.6 s once (F3); 2.2 GiB of VRAM and of commit from the first moment (the title
   committed the pool at once, too). The CPU must not read it: 88 MiB/s. The title's own protection says it
   will not; M1 is the census that proves it. xmem's own code never reads a provided range
   (`XL_MEM_PROVIDED_BAR`, 11.1).
3. GPU-written textures whose address lies in the pool may be placed on the pool's heap at the same offset
   (F3b) when the host's size and alignment fit inside the title's allocation: then they cost no second
   allocation. MSAA and anything that does not fit goes to a render-target heap and the pool bytes under it
   stay unused (counter `pool_bytes_shadowed`).
4. Texture bytes the title's CPU writes into the pool cannot be de-tiled by the CPU there (they are in VRAM).
   They are de-tiled **on the GPU**: a compute pass reads the pool buffer and writes the host texture through
   an integer-format intermediate, using one permutation table per (swizzle mode, element size) taken from
   `xg_xs.dll`. Until that pass exists, step B is only allowed if the title creates no CPU-filled textures in
   the pool (counter `cpu_textures_in_wc_pool`; if not 0, step A).

**D6. `PAGED_SHARED`: a small graphics range the title fills with pages gets contiguous storage of its own.**
1. For a graphics, mappable, CPU-accessible reservation of at most 512 MiB xmem creates one section of the
   reservation's size (for the title's 185 MiB: one section for the *original* reservation, before the title
   cuts it into five pieces; the pieces are views of it). The graphics module pins it as one region (D4.2).
   The title's 174 MiB unordered-access buffer at 0x80B00000, which spans three pieces and which the GPU
   writes, is then one host buffer range, coherent for CPU and GPU with no copy and no tracking.
2. **Storage of a physical page is bound at its first mapping** (change X3), not at allocation:
   mapped first into a `PAGED_SHARED` range at offset o, the page's storage *is* section offset o (no chunk,
   no copy: a console page is not zeroed either). Mapped first elsewhere, it gets a chunk slot as today.
3. A page that already has contents and is then mapped into a `PAGED_SHARED` range moves: 64 KiB are copied
   in (3 us), its other views are re-pointed to the new storage, the journal says `XL_MEM_MOVED`. Mapping
   another page over an occupied slot moves the old page out to a chunk the same way if it is still
   allocated and shown elsewhere; otherwise nothing is copied.
4. Until X3 exists the same ranges work as `PAGED_MIRRORED` (D7): correct, but the 174 MiB buffer then costs
   mirror copies and, because the GPU writes it, a write-back at fences (D7.4): M6 will show whether that is
   tolerable for a first run; it is not the target.

**Descriptor storage** lies in this range (the title's allocator hands the driver's requests for descriptor
heaps addresses there; the heap of 1,245,184 entries starts at 0x80000000).
- Entries the title writes through the device's calls: the host descriptor is written by that call; the
  title-side bytes are RAM the host GPU never reads [d3d].
- **Entries the title writes as data**: the last 27 MiB of that heap (entries 360,448 to 1,245,183) are also
  the start of the 174 MiB buffer. They are raw console descriptors written by the title's CPU. Rule: these
  432 pages are write-watched (D9); at the sync point before a submission (D7.2) each page that was written
  is compared with a shadow of its previous bytes (27 MiB of RAM, counted) and each changed entry is
  translated into a host descriptor (owner lookup of the address in it, 5.3; 0.07 us to write, F7). Cost per
  written page: 1.65 + 2.9 us for the watch, about 3 us for the compare, plus the changed entries. This is
  the only place where bytes are compared, and only pages the CPU wrote since the last submission.
- The host heap holds 1,000,000 entries (L7), the title's 1,245,184. Entries below 360,448 keep their index.
  For the data-written entries the memory side offers a **slot pool with an index buffer**: 639,552 host
  slots, and a 4-byte-per-entry table (3.4 MiB, in the same pinned range, so the GPU reads it in place) that
  maps a title entry to its host slot, maintained by the same sync. Whether translated shaders index through
  that table or whether entries below 1,000,000 keep their index is decided with the shader work; the
  counters `descriptor_slots_used / peak / refused` exist either way. (The previous layer saw at most 387,562
  of the pool in use.)

**I3.** A region's host buffer exists exactly as long as its range; xmem announces a release *before* it
frees or unmaps (11.1), the graphics module drops the region from the address map, waits for the queues'
fences and closes buffer and heap, then answers. No heap is ever open over memory that is gone.
**I4.** No title buffer spans two regions: guaranteed by D4.1 and D6.1 for in-place ranges; counted
(`binds_across_regions`, must be 0) for the rest (D7.1).

---

## 5. Ranges assembled from pages: the host's copy of the console's GPU page table

### 5.1 Slabs

**D7. For `ALIAS` and `PAGED_MIRRORED` ranges the host keeps a real GPU page table: reserved buffers whose
tiles are mapped to VRAM tiles.**
1. **Slabs.** One host reserved buffer of 4 GiB per 4 GiB of title address space that such a range touches
   (created on the worker when the range is reserved: 0.2 ms, no memory, F5; 4 GiB because of L7). The
   title's 24 GiB alias reservation is 6 or 7 slabs. `host address = slab base[address >> 32] + low 32 bits`:
   a console GPU address keeps all its offsets. A D3D12 tile is 64 KiB like a console page, so one console
   page-table entry is one host tile mapping. A placed buffer that straddles a 4 GiB boundary gets a reserved
   buffer of exactly its pages, and the address map points those pages at it.
2. **Mirror tiles.** The VRAM image of one physical page of buffer data: a tile of a tile-pool heap (default
   heap, 64 MiB = 1,024 tiles, bitmap allocator), keyed by the physical page (table: 4 bytes per page, 1 MiB
   for 16 GiB). All GPU addresses that show the page map their slab tile to it (F6). Filling and refreshing:
   the page's bytes are copied from the layer's window into a staging block in a GPU upload heap (2.9 us,
   F10) and from there to the tile on the layer's queue (VRAM to VRAM).
   **Sync point:** the title thread that calls `ExecuteCommandLists` takes the list of watched pages written
   since the last submission (`xl_mem_dirty_take`), re-arms their watch, and hands them to the worker; the
   submission's GPU-side wait (D10) orders the copies before the lists. The title thread does not copy.
3. **Mirrors are made on demand**: by the creation of a placed buffer over aliased pages, or by the first
   bind of an address in a slab page that has no mirror yet. The bind itself always succeeds (a slab address
   is always valid); the address map marks unmirrored slab pages with a reserved region index, so only that
   first bind takes the slow path (enqueue the job, count `mirror_first_bind`). Until the job is done the
   tile is unmapped; D10 keeps the GPU from running the list before it is.
4. **GPU writes** into a mirrored buffer (a placed buffer with unordered access, or a copy destination) are
   not visible to the CPU by themselves (L8). When the title signals a fence on a queue after lists that
   wrote such a buffer, the layer copies the written buffer's tiles back into the pages (readback block, then
   the window) and completes the title's fence only after that. Granularity is the placed buffer; the copy
   runs at 26.5 GiB/s (F8) plus one memory copy. This is why a large GPU-written buffer belongs in a `PAGED_SHARED` range (D6).
5. **Unmapping.** When the last GPU address of a page goes, its slab tiles are set to null in one batched
   call and the pool tile is freed after both queues' fences have passed (deferred release, D12.4 and section 10).

Costs to hold against a frame: `UpdateTileMappings` batched is 0.7 to 2.8 us per tile on the worker, and one
call keeps the layer's queue busy 0.5 to 1.3 ms (F6). All calls of one journal batch are merged into one
call per slab. They run on the layer's queue, never on the title's (M5 checks that the title's queue does
not stall behind them).

### 5.2 The page-mapping calls

`RegisterPagePoolX` records the pool's range. `CopyPageMappingsX / BatchX / ClearPageMappingsX` arrive on a
title thread in the queue object: that thread calls `xl_mem_alias` per range (table writes, 0.002 us a page),
takes a job number and returns. The journal entries (`XL_MEM_ALIASED`) are what the image worker acts on.
The console applies these calls on the GPU's timeline; the host does the same: their effect is ordered
against the title's lists by the job number that the next submission waits for (D10).

### 5.3 Who owns a GPU page

One table per `ALIAS` / `PAGED_*` / pool range, 4 bytes per 64 KiB (1.5 MiB per 24 GiB, committed as
touched): the first resource record placed over that page; records over the same page are chained through a
4-byte link in the record. It answers "which placed resources does this change touch" (journal entry to
images) and "what does this console descriptor point at" (descriptor translation, D6) without a search.
xmem provides the reverse of its own table, physical page to the addresses that show it (11.1), so that a
DirectStorage write, which names a CPU address, finds the GPU addresses and through this table the textures.

---

## 6. Textures (question 2)

**D8. A title texture is a record until it is needed; then one host texture in VRAM and one upload per
change of its bytes.**
1. **Record.** 64 bytes as built [d3d] plus 16 bytes for textures that take uploads: link in the owner table,
   16-bit mask of mips whose pages are all present, 16-bit mask of mips uploaded and current, layout class,
   job number. 100,000 placed textures: 8 MiB. The console layout (offset and size of each mip in the title's
   memory, block size, swizzle mode) is asked from `xg_xs.dll` once per distinct description and cached by
   description (a few thousand classes), not stored per texture.
2. **When it is uploaded.** A mip is uploaded when all three hold: (a) a view of the texture exists (the
   device's view-creating calls and descriptor copies are out of line [d3d], so the module sees the first
   one; a console descriptor written as data counts when it is translated); (b) every page under the mip's
   byte range is present (mapped or aliased) and has no DirectStorage write in flight (xmem counts those per
   page, 11.1); (c) the mip is not current. So a texture nobody views is never uploaded, and a page that is
   aliased before its read completes is not uploaded twice. On the Series layout the small mips lie first
   and mip 0 last, so a texture mapped from its start upwards becomes usable mip by mip.
3. **How.** An upload worker reads the mip from the layer's window (RAM, 25 GiB/s), de-tiles it with the
   class's permutation into a staging block in a GPU upload heap in the host's row-major footprint
   (write-only, 21 GiB/s, F3), and records `CopyTextureRegion` on the layer's queue (VRAM to VRAM: a 16 MiB mip
   in 0.19 ms, F8). The CPU pass is bounded above by 8.4 to 14.4 GiB/s per core (F12; M4 measures the real
   one with the SDK's layouts). The watch on the pages is armed **before** the bytes are read; a write during
   the pass makes the mip not current again.
   Shape of the de-tiling tables (to write ourselves and to verify texel by texel against `xg_xs.dll` for
   every class the title uses): blocks of 256 bytes, 4 KiB or 64 KiB lie row-major, and inside a block the
   element's offset is the XOR of a per-column and a per-row value (a known property of this GPU family's
   swizzle patterns; the XCL project builds its tables that way and reports agreement with the console's
   layout library for all modes, with the pipe configuration of each console). So a class needs two small
   tables, not one entry per element, and the inner loop walks host rows.
4. **How we know its bytes changed, without scanning.** Three sources, all per page, all through the owner
   table: `XL_MEM_WRITTEN` (DirectStorage wrote the page), `XL_MEM_ALIASED / MAPPED / UNMAPPED` (another page
   is now under the texture, or none), and the write watch (the title's CPU wrote a page that has an image:
   `XL_MEM_CPU_DIRTY`). Each clears the "current" bit of the mips that overlap the page; (2) schedules the
   upload again if a view exists.
5. **Where it lives: placed, not committed, not reserved, by default.** A placed texture costs 4.4 us to
   create and 0.7 us to release (F7) against 310 us committed and against 28 us + at least one
   `UpdateTileMappings` (105 us on the caller and 0.2 to 1.3 ms of queue time) reserved. It is created by the
   upload worker in a texture heap, with the tight-alignment flag (small textures at 512-byte alignment, F7).
6. **Reserved textures, for two cases only**, both decided from the page tables at the moment of first
   upload: the texture is larger than 4 MiB **and** (a) only part of its mips have pages, or (b) its pages
   were re-pointed at least once before (`alias_remaps_of_uploaded_pages` per record > 0). Then the host
   texture is reserved, its tiles come from the tile pool, only mips with pages get tiles, and a mip that
   loses its pages gives its tiles back. Break-even behind the 4 MiB: one tile-mapping call costs the CPU as
   much as de-tiling about 1 MiB and costs the queue 0.2 to 1.3 ms, so for small textures a fresh placed
   texture and a new upload is cheaper than any remapping.
   A texture that became partial after it was placed whole keeps its VRAM (`placed_bytes_over_unmapped_pages`
   says how much); the residency worker converts it to reserved if that lasts (D12.4).
7. **Not chosen now, kept as the deepest variant: tiles keyed by physical page.** If, for the title's
   swizzle modes, every 64 KiB block of the console layout covers exactly the texels of one D3D12 standard
   tile (plausible from the block sizes: BC7 256x256 texels on both sides; to be proven with `xg_xs.dll`,
   M9), a page of texture data could have one VRAM tile holding its de-tiled texels, and the title's
   `CopyPageMappingsBatchX` would become `UpdateTileMappings` with no upload at all when pages are re-pointed.
   It is the exact picture of the console, but pays F6 on every mapping; take it only if M9 holds and the
   remap counter is high.
8. **GPU-written textures** (render targets, depth, unordered access) have no upload and no watch. Their
   title-side memory is not touched by the layer. If the title's CPU reads that memory it reads what RAM
   holds, not what the GPU drew (L8); a title that wants pixels back copies them into a buffer, and buffers
   are in place or written back at fences. A diagnostic switch (`XL_TRAP_GPU_TEXTURE_READS=1`: no-access watch
   on such pages, log the first touch) exists to prove the title does not do it; no copy-back is built until
   it does.
9. **Use before the upload is done** cannot show garbage: D10.

---

## 7. Budgets, residency, spilling (question 3)

### 7.1 VRAM

**D11. One owner of VRAM bytes: `xs::vram`. Every host heap is created and released there and nowhere else.**

| Heap class | Type | Block | What is in it | Allocator |
|---|---|---|---|---|
| `TEX` | default | 64 MiB; larger than 32 MiB: own heap | placed textures | first fit over 4 KiB units as built [d3d], tight alignment |
| `RT` / `RT_MSAA` | default (4 MiB alignment for MSAA) | 64 MiB; own heap above 32 MiB | render targets, depth, UAV textures | same |
| `TILE` | default | 64 MiB = 1,024 tiles | mirror tiles, tiles of reserved textures | bitmap, lowest free first |
| `STAGE` | GPU upload | 64 MiB blocks, 256 MiB at most | staging for uploads and mirror copies | ring per block, freed by fence |
| `POOL` | GPU upload | size of the title's pool | step B only (D5) | the title's own |
| `READBACK` | readback (RAM) | 16 MiB | fence write-back, title readback buffers | ring / as built |
| not ours, in the reserve | | | swap chain, descriptor heaps (30.5 MiB per million, F11), pipelines, upscaler | |

**D12. Budget and residency.**
1. `limit = QueryVideoMemoryInfo(local).Budget - 1,024 MiB`, read at every present on the residency worker's
   wake-up (0.6 us). The layer also asks the OS for a reservation (`SetVideoMemoryReservation`) of what it
   holds, up to the available 7.7 GiB (F1), so that the budget is not cut under it while it is in front.
   `XL_VRAM_LIMIT_MB` overrides (tests force eviction with it).
2. **Growing ahead**: the residency worker keeps one empty block of `TEX`, `RT` and `TILE` ready whenever
   usage is below the limit; no creation call and no upload worker ever waits for `CreateHeap` (1.1 ms, F7).
   Empty blocks beyond one per class are released after 120 frames without use.
3. **What can be dropped**: host textures of CPU-filled title textures. They are a cache of title RAM; the
   record stays, the upload repeats on the next need. Mirror tiles can be dropped the same way (refilled
   from RAM). Render targets, GPU-written buffers' tiles and the `POOL` cannot.
4. **Order of dropping: last GPU use in frames, found without touching the draw path.** Textures reach
   draws through descriptor tables, so a draw does not name them. Per list the module already counts table
   binds; under pressure only (usage above 85 % of the limit) it additionally stores each bound table's base
   in a small per-list array, and the residency worker, between frames, marks the resources named by those
   host descriptor ranges (table: 4 bytes per host descriptor slot, 4 MiB) with the frame number in the
   record's 24-bit `last_use`. Without pressure nothing is recorded and `last_use` is the frame of the last
   view creation.
   Victims are taken oldest first until usage is under 80 %; their descriptor slots are pointed at a null
   descriptor in one pass over that table (about 0.5 ms on the worker for a batch); their VRAM is freed after
   the fences of the frames that could still use them (two presents). A victim that is viewed again goes
   through D8.2 again (`reupload_after_eviction` counts it).
5. **Never on a title thread.** Eviction, conversion (D8.6), heap creation and release run on the residency
   worker between a present and the next submission; they take the vram lock that only creation and
   destruction take [d3d], never a lock of the draw path. `Evict` / `MakeResident` are not used at all:
   their cost is deferred by the host into the next use (F7), i.e. into a frame.
6. **Spilling is a counted failure.** Checked at every present:
   - `vram_over_budget_frames`, `vram_over_budget_peak`: local `CurrentUsage > Budget`;
   - `nonlocal_unexplained_bytes`: non-local usage minus what the layer pinned and its readback heaps; more
     than 64 MiB means the driver is keeping something of ours in system memory;
   - `heap_create_failed`, `make_resident_failed` (any failing HRESULT of the vram owner);
   - `eviction_short`: eviction ran and usage is still above the limit (what is left cannot be dropped).
   Each prints one log line when it first leaves 0 and is in the exit report.

**I5.** `sum of heap sizes by class == counters == what the audit finds by walking the block table`, and
`local CurrentUsage <= sum + reserve`. **I6.** A host texture or tile is released only by its owner record or
by eviction, and only through the deferred-release queue.

### 7.2 RAM and commit

**D13. The title lives inside the console's partition; the layer's commit is the title's plus VRAM plus a
bounded rest.**
1. xmem accounts everything the title asks for (committed ranges, bound pages, title heaps) against
   `title_limit` (13,312 MiB Series X, 8,572 MiB Series S, `GULFSTREAM_TITLE_MB` overrides) and answers above it
   as the console does: fewer pages than asked, or failure. The title's own streaming budget then keeps both
   of our budgets: images exist only for bytes the title holds.
2. Commit of the process = title memory (at most the limit) + adopted sections + VRAM heaps (1:1, L6) +
   readback + metadata (tables of xmem 2.7 MiB [xmem]; records 8 MiB per 100,000 textures; owner and slot
   tables about 10 MiB; descriptor shadow 27 MiB). Worst case about 13.3 + 14.2 + 0.5 = 28 GiB against a
   commit limit of 67 GiB with 20 GiB used by the rest (F2); expected 22 to 26.
3. **Governor** (a thread in xmem, 4 times a second, never a title thread): reads the system's commit
   headroom. Below 6 GiB: level 1, the graphics module releases its spare blocks and staging down to one
   block and evicts down to 70 %. Below 3 GiB: level 2, xmem refuses new pages (the call allows fewer) and
   new commits until headroom is back, and says so in the log. The graphics module reports every heap it
   creates or releases to xmem (`xl_mem_report_commit`) so that the report at exit shows the whole sum.
4. What RAM is *not* given back: the copy in RAM of bytes that also have an image (texture pages after their
   upload). The title holds those pages; the host cannot return single pages of a chunk (L5), and the CPU
   may read them. The counter `ram_bytes_with_image` says how much it is. With deferred binding (D6.2) pages
   that are allocated but never mapped cost nothing, and with lazy views [xmem] pages only the layer and the
   GPU touch cost no view and no page-table memory.

**I7.** `title bytes <= title_limit`. **I8.** `image bytes <= title graphics bytes x 1.1 + host render
targets`; the factor covers host layouts that are larger than the console's and is measured (M8).

---

## 8. Imitating the console at the lowest level the title sees (question 6)

| What the title sees on the console | On the host | How close |
|---|---|---|
| a partition of fixed size, exclusive | xmem's `title_limit` (D13.1) | exact in size; not exclusive (other programs use RAM and VRAM: governor, budget) |
| physical pages named by number, 64 KiB, 2 MiB clusters | numbers as built [xmem]; storage bound at first mapping (D6.2) | exact for everything the title can observe; a page's bytes may move when it enters a `PAGED_SHARED` range (invisible: all its views follow) |
| mapping pages into a reservation, mapping over mapped pages, the same page at several addresses | one 64 KiB view per mapping [xmem] | exact; 2 to 3 us per page instead of a page-table write (or 0.2 us with lazy views) |
| GPU page tables changed by `CopyPageMappings*`, on the GPU's timeline, CPU tables untouched | table entry in xmem + tile mapping of a slab or (re)upload of a texture, ordered by a fence against the title's lists | exact in order and effect for buffers (one tile per page, F6); for textures the effect is an upload, not a mapping (L4), unless D8.7 is taken |
| GPU address = CPU address | host address = title address + a constant per pool, per `PAGED_SHARED` range, per 4 GiB of slab | all offsets and all arithmetic of the title stay valid; the number itself differs (L1). One or two table reads per bind |
| the CPU writes, the GPU sees it at once (and back) | in place for pools and `PAGED_SHARED` (exact); for mirrored pages at the next submission / at the title's fence (L8) | exact where it is in place; at the lawful points elsewhere |
| write-combined, GPU-optimal memory | step A: cached RAM the GPU reads over the bus; step B: VRAM the CPU writes through the BAR | step B is the same thing as the console's; reads are slower than the console's (88 MiB/s) |
| the driver takes its memory through the title's allocator hooks | as built on main: descriptor heaps and committed resources ask the title's allocator with the console driver's attributes | exact for the requests the device module makes; command and writeback memory are asked the same way as they are written |
| descriptors are data the title may write itself | watched pages + translation at the sync point (D6) | works for CPU-written descriptors; a descriptor the GPU writes cannot be honoured (not seen in this title) |
| the hypervisor | nothing | not reachable, not needed (L9) |

**D14. Translating a title GPU address.** There are three places a console GPU address reaches the host,
and none is a shader:
1. **Binds by address** (vertex, index, constant buffers, root views, indirect arguments): address map,
   `host = address + region.delta`. The map is one 256 KiB leaf per 4 GiB (4 bytes per 64 KiB), behind a
   one-entry cache per list, as built [d3d], with slabs, pools and `PAGED_SHARED` ranges all being regions.
   0.5 ns when a draw's binds stay in one region, 1.3 to 1.6 ns otherwise (F12): at 12,000 draws with 6
   address binds each that is 0.04 to 0.12 ms per frame over all recording threads. A table of one constant
   per 4 GiB alone would be 0.24 ns but cannot express pools placed by the host; not worth a second path.
2. **Descriptors** (views of buffers by address, placed views, console descriptors written as data): owner
   table at creation or translation time; the host descriptor holds the host resource and an offset.
   Nothing per draw: a table bind is handle arithmetic.
3. **Resource creation at an address**: the record keeps the title address; its image is found by the owner
   table.
Root constants carrying a base address are not needed: host shaders never see an address. Placing host
resources so that offsets are preserved is exactly what regions and slabs do; preserving the absolute number
is what the host refuses (L1).

This rests on the shader work's binding rule (`src\shader\README.md`): a translated shader takes its
resources where the title's root signature puts them, and the device module passes root arguments through
with addresses translated. Two things that rule does not cover yet are loads the native code makes from a
plain address: user data spilled to a table in memory, and the "global table" pointer. If those have to be
served as raw loads (the way the XCL project serves all memory, section 12.4), the shader needs **one host
buffer per 4 GiB of title addresses with the offset = the low 32 bits**. Slabs are exactly that for
page-mapped ranges. A pool pinned in RAM cannot be put into a slab (L2); a pool that is a GPU upload heap
can (F4). So: (a) xmem places every graphics range so that it does not straddle a multiple of 4 GiB (cheap,
decided now, change X2); (b) if raw loads by address become necessary, step B of the write-combined pool
(D5) stops being an optimisation and becomes the way to make the whole GPU-visible address space one array
of slabs; the cached pools would then need mirror tiles or a second, per-pool binding.

---

## 9. Threads and locks (question 5)

| Thread | Does | Never does |
|---|---|---|
| title threads recording lists | address map reads, owner-table reads, host list calls; under pressure one store per table bind | take any lock; create host objects; wait |
| title thread in `ExecuteCommandLists` / `Signal` / `PresentX` | `xl_mem_dirty_take` (the pages written since last time), re-arm, enqueue; one `Wait` on the layer's fence if jobs are open (D10); on `Signal` after GPU writes into mirrored buffers: enqueue the write-back and chain the title's fence behind it | copy memory, call `UpdateTileMappings`, create or release heaps |
| title threads in `XMem*` | xmem's own work under its stripe locks [xmem]; one journal entry | call into the graphics module (the range event at reservation and release is the exception: start-up and shutdown) |
| title threads in creation calls (`CreatePlacedResourceX`, views) | fill a record, link it into the owner table (per-page compare-and-swap), possibly enqueue an upload | allocate VRAM, upload, wait |
| **image worker** (1) | reads the journal, turns entries into jobs (tile mappings, mirror copies, upload requests, drops), merges tile mappings per slab, submits on the layer's queue | touch title lists |
| **upload workers** (2, more if M4 says so) | create placed textures, de-tile into staging, record copies, submit | block on the title |
| **residency worker** (1) | budget, grow ahead, eviction, conversion, deferred releases, audit, counters every N seconds | run during a submission's critical path: it works between present and the next submission and yields at 2 ms |
| xmem governor (1) | commit headroom, pressure levels | call the graphics module on a title thread |
| xmem's exception handler (on the faulting title thread) | lift one page's protection, set one bit in the dirty set, append to the journal | call another module, take a lock, allocate |

Locks: xmem's 256 stripes (mapping calls) are never needed by a recording thread. The vram lock is taken by
workers and by title threads only in destruction calls. The address map and owner tables are written by
compare-and-swap or under a writers' lock and read without one; a region's slot is published before the leaf
points at it and withdrawn before it is reused [d3d].

**D10. Ordering without stalls: one fence of the layer, GPU-side waits.**
Every job that changes what the GPU sees (tile mapping, mirror copy, upload of a viewed texture, descriptor
translation is immediate and needs none) gets a number when it is enqueued; the layer's queue signals the
fence with that number when the job's commands have run. A submission of the title reads "last number
enqueued so far"; if the fence is behind, it calls `Wait(fence, number)` on the **title's host queue** before
`ExecuteCommandLists`. The thread returns at once; the GPU starts those lists when the images are there.
Consequences: a list never samples a texture that is still being uploaded and never reads an unmapped tile;
the price of a burst is a late GPU start, shown by `gpu_wait_count` and `gpu_wait_ms` (sum and worst per
frame). `XL_UPLOAD_WAIT_MB` (default 64) bounds it: if more than that is still to be uploaded for one
submission, the oldest part is waited for and the log names the rest (a visible late texture is then a
counted event, not a silent one).

**I9.** No function reachable from a title recording thread contains a lock acquisition, a system call or a
host object creation; checked by the cost counters of `xs_cost` (calls of each host creation function per
thread kind) and by a debug build that asserts on the thread's role.

---

## 10. Leaks (question 4)

**D15. Ownership.** Each host or OS object has one owner kind, one creating function and one destroying
function; counters change only there.

| Kind | Owner | Created | Destroyed |
|---|---|---|---|
| chunk section, range section, views, window views | xmem | binding a page / reserving a range / mapping | last page unbound / range released / unmapping |
| watch (per page) | xmem, on request of an image | image made | image dropped, page unmapped or freed |
| pinned heap + region buffer | graphics, per range | range event "created" | range event "releasing" (I3) |
| slab | graphics, per 4 GiB of an `ALIAS` / mirrored range | range event | range event |
| VRAM block | `xs::vram` | grow ahead / own-heap request | empty for 120 frames, pressure, shutdown |
| placed or reserved host texture | the title's resource record | upload worker | record destroyed, eviction, conversion; always via deferred release |
| mirror tile | physical page (reference count = GPU addresses showing it) | mirror job | last address gone, page freed, eviction |
| staging / readback block range | the job | job start | the job's fence |
| descriptor slot of the pool, shadow page | descriptor translation | first translation of an entry / first watch of a page | entry overwritten or heap destroyed / range released |
| record, region slot, job, list node | fixed pools (64 KiB slabs, free lists) | | never returned to the OS; counted as pool bytes |

**D16. The ledger.** One structure, `xl_ledger`, in each module: per kind `objects_now, bytes_now, created,
destroyed, peak_bytes`. Printed every `XL_LEDGER_SECONDS` (default 30) as *differences to the baseline*
taken when the title's device set-up is done, and in full at exit.
- At exit, after the title has destroyed its device or the process is told to end and the modules run their
  shutdown: every title-driven kind must be 0; layer singletons (spare blocks, slabs, staging) are released
  and must be 0 too; a non-zero line is printed as `LEAK <kind> <objects> <bytes>` and `xlaunch` returns a
  failing exit code in test mode.
- While running, three identities are checked by the residency worker's **audit** every 30 s
  (`XL_MEM_AUDIT=1`, on by default in debug builds): (a) sum over live records with a host texture = bytes
  of kind "host texture"; (b) number of pages with a mirror = tiles in use of kind "mirror"; (c) block table
  = heap counters (I5); and in xmem (d) views found by walking range tables = `views_now`, (e) bound pages =
  chunk slots in use. A mismatch names the kind and the difference; it is a leak or a double release at the
  moment it happens, not at exit.
- Against the OS: local `CurrentUsage - sum of our heaps` and `process commit - (title + heaps + metadata)`
  are logged with the ledger; either growing over time is a leak outside our counters (driver objects,
  command allocators).

**D17. Test strategy.** A harness `xmem_vram_test.exe` (in `src\d3d12_xs\test`, built by `build.cmd`) drives
the real `xmem.dll` and `d3d12_xs.dll` through their real entry points with no title:
1. *Patterns*: (a) the streaming loop: allocate pages, map, write through the window with `xl_mem_wrote`,
   alias, place a texture, create a view, submit a list that samples it, clear the alias, destroy, unmap,
   free; (b) the same with buffers and binds by address; (c) partial mapping and remapping of a large texture;
   (d) pools: commit, place buffers and render targets, decommit in part, release; (e) the `PAGED_SHARED`
   range with pages moving in and out; (f) descriptor pages written as data; (g) everything at once from 8
   threads with random order and random early destruction.
2. *Assertion*: after N cycles of each pattern the ledger equals the baseline for every kind (zero net
   growth), local video memory usage and process commit are within 16 MiB of the baseline after the deferred
   releases have drained, the audits passed throughout, no spill counter moved.
3. *Forced pressure*: the same with `XL_VRAM_LIMIT_MB=512` (eviction and re-upload on every cycle) and with
   `GULFSTREAM_TITLE_MB` small (refusals), same assertion, plus: every sampled texel compares equal to the
   reference after re-upload.
4. *Replay*: `XL_MEM_TRACE=<file>` writes the journal and the memory-relevant device calls of a real run
   (addresses and sizes only, no title data); the harness replays a trace, so that every leak found in the
   game becomes a regression test without the game.

---

## 11. Interfaces (question 7)

### 11.1 Additions to `src\common\xl_mem.h` (xmem.dll)

```cpp
// ---- class of a range: decided once in XMemVirtualAlloc (design D1), never changed.
enum xl_mem_class : uint32_t {
    XL_MEM_CLASS_CPU            = 0,  // RAM only
    XL_MEM_CLASS_CPU_PAGED      = 1,  // mappable, not graphics: pages come and go, the GPU never sees this range
    XL_MEM_CLASS_LAYER          = 2,  // fence and command memory: the layer reads and writes it, no GPU image
    XL_MEM_CLASS_SHARED_CACHED  = 3,  // committed graphics pool the CPU reads: one section, pinned by the graphics module
    XL_MEM_CLASS_SHARED_WC      = 4,  // committed write-combined graphics pool: as 3, or provided VRAM (XL_MEM_PROVIDED_BAR)
    XL_MEM_CLASS_PAGED_SHARED   = 5,  // small mappable graphics range with one section of its own: pages move in
    XL_MEM_CLASS_PAGED_MIRRORED = 6,  // large mappable graphics range: pages stay in chunks, the GPU gets mirror tiles
    XL_MEM_CLASS_ALIAS          = 7,  // graphics range without CPU access: table entries only (xl_mem_alias)
    XL_MEM_CLASS_GPU_ONLY       = 8,  // committed graphics memory the CPU may not touch: address space, no commit
};
// New in xl_mem_info:   uint32_t cls;          // xl_mem_class
//                       uint32_t range_id;     // small number, stable for the range's life, index for other modules' tables
//                       void* range_section;   // classes 3, 4 (not provided), 5: the ONE section behind the whole range
//                       uint64_t range_section_offset;   // of range_base in it (0 today)
// `section` / `section_offset` keep their meaning for pages in chunks.

// ---- ranges come and go: the graphics module pins, makes slabs, and must let go BEFORE the memory is gone.
enum : uint32_t { XL_MEM_RANGE_CREATED = 1, XL_MEM_RANGE_RELEASING = 2, XL_MEM_RANGE_SPLIT = 3 };
struct xl_mem_range {
    void* base; size_t size; uint64_t xmem_flags; uint32_t protect, kind, cls, range_id, page_size;
    void* range_section; uint32_t provided;   // XL_MEM_PROVIDED_* bits, 0 if xmem's own memory
};
// Called on the thread that reserves or releases, after CREATED took effect and before RELEASING takes effect.
// RELEASING returns only when the callee holds nothing of the range (invariant I3). The callee must not call
// back into a mapping function of xmem for that range. SPLIT: the title cut a placeholder; `range` is a piece.
typedef void (*xl_mem_range_event)(void* context, uint32_t what, const xl_mem_range* range);
XL_MEM_API void   xl_mem_on_range(xl_mem_range_event callback, void* context);
XL_MEM_API size_t xl_mem_ranges(xl_mem_range* out, size_t max);          // the ranges that exist now

// The graphics module opened a host heap over [base, base + bytes) (pinned = true) or closed it. While pinned,
// xmem treats MEM_DECOMMIT and protection changes of the title inside it as book-keeping (the host refuses them
// for pinned private memory; measured) and does not free or unmap it without XL_MEM_RANGE_RELEASING.
XL_MEM_API bool xl_mem_set_pinned(void* base, size_t bytes, bool pinned);

// ---- backing provider, second version (replaces xl_mem_backing): the provider also sees the class and says what
// it gave. XL_MEM_PROVIDED_BAR: video memory mapped through the BAR; reads are about 300 times slower than writes:
// xmem must never read it (no zero checks, no copies out of it), must not hand it to the default allocator's page
// heaps, and reports XL_MEM_PROVIDED in kind. NO_DECOMMIT / NO_PROTECT: as for pinned memory.
enum : uint32_t { XL_MEM_PROVIDED_BAR = 1, XL_MEM_PROVIDED_NO_DECOMMIT = 2, XL_MEM_PROVIDED_NO_PROTECT = 4 };
struct xl_mem_backing2 {
    void* (*allocate)(void* context, size_t bytes, uint64_t xmem_flags, uint32_t protect, uint32_t kind, uint32_t cls,
                      uintptr_t lowest, uintptr_t highest, uint32_t* provided);   // null: declined
    void  (*release)(void* context, void* base, size_t bytes);
    void* context;
};
XL_MEM_API void xl_mem_set_backing2(const xl_mem_backing2* provider);

// ---- where a physical page is shown (the reverse of the tables): CPU addresses (XL_MEM_AT_PAGE) and GPU alias
// addresses (XL_MEM_AT_ALIAS). Lock-free for the first entry (4 bytes per page), a short list under a stripe
// lock beyond it. Returns how many were written; *more = true if `max` was too small.
struct xl_mem_shown { void* address; uint32_t state; uint32_t range_id; };
XL_MEM_API size_t xl_mem_shown_at(uint32_t page, xl_mem_shown* out, size_t max, bool* more);

// ---- write watch on pages that have a GPU image. One-shot per page: the first write by the title's CPU through
// ANY view of the page lifts the protection, puts the page into the dirty set and appends XL_MEM_CPU_DIRTY
// (address of the fault, page) to the journal; the title continues. Arming a page with no CPU view (unmapped,
// lazy) arms the view when it appears. Reads never fault. Arming is idempotent. Not possible for provided or
// pinned-private memory: returns false there.
XL_MEM_API bool   xl_mem_watch_pages(const uint32_t* pages, size_t count);
XL_MEM_API void   xl_mem_unwatch_pages(const uint32_t* pages, size_t count);
XL_MEM_API bool   xl_mem_watch_range(const void* address, size_t bytes);    // for PAGED_SHARED / pool addresses
XL_MEM_API void   xl_mem_unwatch_range(const void* address, size_t bytes);
// Takes and clears the set of pages (or 64 KiB units of watched ranges, as addresses) written since the last
// take. Called by the graphics module at each submission. Wait-free against the exception handler.
XL_MEM_API size_t xl_mem_dirty_take(uint32_t* pages, size_t max_pages, void** addresses, size_t max_addresses,
                                    size_t* address_count);

// ---- DirectStorage and other layer writers: a write is announced, then reported. Between the two the page
// counts as "being written" and no image is made of it.
XL_MEM_API void xl_mem_writing(const void* address, size_t bytes);          // request accepted, destination known
// xl_mem_wrote(address, bytes) as today ends it and appends XL_MEM_WRITTEN.
XL_MEM_API bool xl_mem_pages_quiet(const uint32_t* pages, size_t count);    // none of them is being written

// ---- new journal kinds
//   XL_MEM_CPU_DIRTY = 8    a watched page was written by the title's CPU. address = where, page = which
//   XL_MEM_MOVED     = 9    a page's storage moved (into or out of a PAGED_SHARED range): `here` pointers and
//                           section offsets of that page obtained earlier are dead; address = new CPU address
//   XL_MEM_WRITING   = 10   xl_mem_writing
// Readers that fall behind (`lost`) re-synchronise with xl_mem_walk instead of guessing:
typedef bool (*xl_mem_walk_callback)(void* context, void* address, uint32_t state, uint32_t page, size_t pages);
XL_MEM_API void xl_mem_walk(const void* range_base, xl_mem_walk_callback callback, void* context);

// ---- the title's partition and the system's commit (design D13)
struct xl_mem_budget {
    uint64_t title_limit, title_now, title_peak;        // bytes the title holds: committed ranges + bound pages + heaps
    uint64_t pages_allocated, pages_bound;              // allocated numbers / numbers that have storage
    uint64_t refused_calls, refused_bytes;              // answered "less" or "no" because of the limit or level 2
    uint64_t pinned_bytes;                              // set by xl_mem_set_pinned
    uint64_t reported[8];                               // xl_mem_report_commit by kind
    uint64_t system_commit_limit, system_commit_now;    // as last read by the governor
    uint32_t pressure;                                  // 0 fine, 1 short, 2 critical
};
XL_MEM_API void xl_mem_get_budget(xl_mem_budget* out);
enum : uint32_t { XL_COMMIT_VRAM_HEAPS = 0, XL_COMMIT_STAGING = 1, XL_COMMIT_READBACK = 2, XL_COMMIT_METADATA = 3 };
XL_MEM_API void xl_mem_report_commit(uint32_t kind, int64_t delta_bytes);
// Called from the governor thread only, when the level changes. `want_bytes`: how much commit to give back.
typedef void (*xl_mem_pressure)(void* context, uint32_t level, uint64_t want_bytes);
XL_MEM_API void xl_mem_on_pressure(xl_mem_pressure callback, void* context);
```

What xmem changes inside (for its author; numbered for the build order):
- **X1** `SHARED_*` ranges are one section + one view (not private pages); `range_section` in the query.
- **X2** classes, range events, `range_id`, pinned book-keeping, `title_limit` accounting, governor; no
  graphics range is placed across a multiple of 4 GiB unless the title names the address (D14).
- **X3** storage of a page is bound at first mapping; `PAGED_SHARED` ranges with their own section; moves.
  The table entry of a page gains "where its storage is" (chunk slot or range slot); the window pointer of a
  page in a range section is the layer's view of that section.
- **X4** reverse table (page to addresses), watch (protection per view, handler, dirty set), "being written"
  counts, `xl_mem_walk`, journal kinds 8 to 10. (Specified in section 15, which replaces the watch calls above.)

Invariants xmem keeps: I1 (one home), I3 (release order), I7; the dirty set never loses a write between a
take and the re-arming (the graphics module re-arms *before* it reads the bytes); a journal entry is
appended after the change took effect; `xl_mem_alias`, `xl_mem_shown_at`, `xl_mem_dirty_take` make no system
call. Invariants the graphics module keeps: it never keeps a `here` pointer across `FREED` or `MOVED` of that
page; it reads title bytes only through `here`; it never writes title memory except fence write-back and
readback, each reported with `xl_mem_wrote`; it answers `RELEASING` only when nothing of the range is in use
on any queue.

### 11.2 Inside `d3d12_xs.dll` (namespace `xs`; additions to `xs.h`)

```cpp
namespace xs {

// ---- the address map (extends what is built): every in-place range, every slab is a Region.
enum class RegionKind : uint8_t { Block, PinnedRam, PoolBar, Slab, OwnReserved };
struct Region {
    uint64_t base, size;              // title addresses
    int64_t  delta;                   // host GPU address = title address + delta
    host::ID3D12Resource* buffer;     // the one host buffer (placed over the heap, or reserved)
    uint32_t range_id;                // xmem's
    RegionKind kind;
};
const uint32_t kRegionUnmirrored = 1; // leaf value of a slab page that has no mirror tile yet (slow path of a bind)
uint64_t host_address(List* list, uint64_t address);            // 0.5 ns typical; takes the slow path once per page
bool     host_range(uint64_t address, uint64_t bytes, const Region** region, uint64_t* offset);   // false: spans regions

// ---- who is placed over a GPU page (4 bytes per 64 KiB per range; records chained through Upload::next_owner)
Resource* owner_first(uint64_t address);
void      owner_link(Resource* r);        // creation
void      owner_unlink(Resource* r);      // destruction

// ---- what a placed texture that takes uploads keeps besides its 64-byte record: 16 bytes
struct Upload {
    uint32_t next_owner;       // next record over the same first page
    uint16_t present_mips;     // every page under the mip is mapped or aliased, none being written
    uint16_t current_mips;     // uploaded and not changed since
    uint32_t layout_class;     // index into the cache of console layouts (xg_xs), by description
    uint32_t job;              // number of the last upload job, for D10
};

// ---- VRAM: the one owner (extends vram:: as built)
namespace vram {
enum Class : uint8_t { TEX, RT, RT_MSAA, TILE, STAGE, POOL, READBACK, UPLOAD, ClassCount };
HRESULT place(Class cls, uint64_t size, uint64_t alignment, Place* out, host::ID3D12Heap** heap, uint64_t* offset);
void    release(Place place);                       // immediate; callers go through release_after
void    release_after(Place place, host::ID3D12Resource* resource, uint64_t title_fence, uint64_t layer_fence);
uint32_t tile_take();  void tile_give_after(uint32_t tile, uint64_t title_fence, uint64_t layer_fence);
uint64_t limit();  uint64_t in_use();               // bytes of heaps, all classes that are video memory
void    tick_after_present(uint64_t frame);         // residency worker: budget, grow ahead, eviction, releases, audit
void    on_pressure(uint32_t level, uint64_t want_bytes);
}

// ---- images: everything that turns journal entries and title calls into GPU state
namespace image {
void on_range(uint32_t what, const xl_mem_range* range);       // pin / slab / let go (I3)
void on_journal(const xl_mem_change* changes, size_t count);   // image worker
void texture_placed(Resource* r);                              // creation call: record + owner link only
void view_created(Resource* r);                                // first view: makes it "needed" (D8.2)
void resource_destroyed(Resource* r);
void mirror_needed(uint64_t address, uint64_t bytes);          // placed buffer over aliased pages, or first bind
uint64_t before_execute(Queue* queue);                         // dirty take, enqueue, returns the job number to wait for
void gpu_wrote(Queue* queue, Resource* buffer);                // a list of this submission writes a mirrored buffer
void before_signal(Queue* queue, Fence* fence, uint64_t value);// chains the write-back in front of the title's fence
bool evict(Resource* r);                                       // residency worker only
}

// ---- the layer's own queue and fence (D10)
namespace job {
uint64_t enqueue_upload(Resource* r, uint16_t mips);
uint64_t enqueue_tiles(/* per slab: coordinates, pool tiles, null ranges */);
uint64_t enqueue_copy_pages(const uint32_t* pages, size_t count);
uint64_t last_enqueued();   uint64_t completed();
host::ID3D12Fence* fence();
}

// ---- counters of this design (all in Counters, printed by log_counters and XsLogCounters)
struct MemCounters {
    std::atomic<uint64_t> regions, pinned_bytes, slabs;
    std::atomic<uint64_t> mirror_tiles, mirror_copies, mirror_first_bind, mirror_writebacks, mirror_writeback_bytes;
    std::atomic<uint64_t> textures_recorded, textures_hosted, texture_bytes, reserved_textures, reserved_tiles;
    std::atomic<uint64_t> uploads, upload_bytes, reuploads_written, reuploads_cpu_dirty, reuploads_remapped,
                          reupload_after_eviction, detile_ns;
    std::atomic<uint64_t> tile_mapping_calls, tile_mapping_tiles, tile_mapping_ns;
    std::atomic<uint64_t> gpu_wait_count, gpu_wait_ns, gpu_wait_worst_ns, late_upload_bytes;
    std::atomic<uint64_t> evictions, eviction_bytes, eviction_short, conversions;
    std::atomic<uint64_t> vram_over_budget_frames, vram_over_budget_peak, nonlocal_unexplained_bytes,
                          heap_create_failed;
    std::atomic<uint64_t> binds_across_regions, unresolved_addresses, image_refresh_without_cause;
    std::atomic<uint64_t> descriptor_pages_dirty, descriptors_translated, descriptor_slots_used, descriptor_slots_peak,
                          descriptor_slots_refused;
    std::atomic<uint64_t> ram_bytes_with_image, pool_bytes_shadowed, placed_bytes_over_unmapped_pages,
                          cpu_textures_in_wc_pool;
};
}  // namespace xs
```

Exported by `d3d12_xs.dll` for the launcher and the harness: `XsLogCounters()` (exists), `XsMemLedger(void*
out, size_t bytes)`, `XsMemAudit()` (returns the number of mismatches).

---

## 12. Risks, the measurements that would falsify the design, and the order of building (question 8)

### 12.1 Measurements

| # | Question | How | The design changes if |
|---|---|---|---|
| M1 | Does the title's CPU read its write-combined pool? | diagnostic run: pool backed by RAM, views no-access, the handler classifies each faulting instruction as read or write and single-steps it (slow, 60 s of play, once) | more than a handful of read sites or more than 1 MiB/s read: step B (D5) is dropped for good |
| M2 | Does the GPU lose time reading constants and dynamic geometry from pinned RAM compared with VRAM? | A/B in the harness: 10,000 small draws with constants in a pinned section buffer against a GPU upload heap; then step A against step B in the game, same scene | no difference: stay with step A (simpler); a clear win: step B |
| M3 | Is a 2.2 GiB GPU upload heap created and mapped inside the title's range reliably, and how long does it take with the address space blocked? | `probe misc` 20 times in a fresh process; with the title's start-up threads running | it lands outside or takes seconds: step B only with the address requirement relaxed, or not at all |
| M4 | Real de-tiling speed with the SDK's layouts, per format class | harness with `xg_xs.dll`: permutation per class, 1 GiB of textures | below 2 GiB/s per core: more upload workers, or the GPU de-tile of D5.4 for all textures |
| M5 | Do tile-mapping calls on the layer's queue delay the title's queue? | harness: a render loop on one queue, 100 tile-mapping calls a frame on another; frame times with and without | yes: mirrors move from slabs to per-resource reserved buffers mapped once, and remapping becomes copying |
| M6 | How many pages does the title write per frame in watched ranges, and how many bytes does it write back at fences? | counters `mirror_copies`, `descriptor_pages_dirty`, `mirror_writeback_bytes` in the first runs that reach the world | more than about 200 pages a frame (1 ms): the range in question becomes `PAGED_SHARED` (raise the 512 MiB threshold) or its watch granularity changes |
| M7 | Does a buffer over a *section* heap accept `ALLOW_UNORDERED_ACCESS`, and can a compute shader write through it? (measured only for an address-opened heap) | extend `memprobe` | no: `SHARED_*` ranges the GPU writes through unordered access keep private memory (and lose the watch), or get a second, aliased buffer |
| M8 | Host texture size against console size per format (I8's factor) | harness over the title's distinct descriptions from a trace | above 1.1: the limit of VRAM is the constraint, eviction becomes normal operation and D12.4's tracking is always on |
| M9 | Does a 64 KiB block of the console layout cover exactly one D3D12 standard tile for the swizzle modes the title uses? | `xg_xs.dll`: for each class, the texel rectangles of the pages against `GetResourceTiling` | yes and the remap counter is high: D8.7 replaces D8.6 |
| M10 | How does the title really use the 24 GiB reservations, the 11,360 pages and page pools (order of alias, placement, view; partial mappings; remap rate; buffers or only textures in the alias range)? | the trace of the first run that streams (`XL_MEM_TRACE`) | this decides between D8.5 / D8.6 / D8.7 defaults and whether slabs carry anything at all |
| M11 | Does the pinned 4.8 GiB hurt the rest of the system? | working set, non-local usage, commit over a 30-minute session | it does not on 64 GB; on a 32 GB machine the pools would be pinned in pieces at first GPU use instead (a hitch of 0.2 ms/MiB each) |
| M12 | Does `Wait` on the title's queue for the layer's fence produce visible late frames while streaming? | `gpu_wait_ms` per frame in a drive through the world | worst above 4 ms regularly: upload earlier (at alias time for pages already written), more workers, smaller `XL_UPLOAD_WAIT_MB` |

### 12.2 Risks

1. **The title's use of its memory is not yet seen** (it stops before streaming). Classes for what it did at
   start are certain; everything about aliases, partial textures and write rates is designed from the SDK's
   documented usage and the previous layer's notes. M10 is the first thing to collect; the design keeps the
   expensive mechanisms (slabs, reserved textures, tiles by page) behind events that simply do not fire if
   the title does not need them.
2. **One driver.** F3 to F6 and F9 are properties of this driver version; `probe.exe` is the regression test
   and should run in `setup` after a driver update. Three of them were surprises (tiles beyond 4 GiB, pinned
   memory refusing protection, upload heaps being VRAM).
3. **Pinned memory and the title's decommits**: handled as book-keeping (D4.4); if the title relies on a
   decommitted page faulting, it will not fault. Counted (`decommit_in_pinned`), not expected.
4. **Watches and the host's address-space lock**: `VirtualProtect` takes the process lock that mapping calls
   also need [xmem]. Re-arming is batched per run of pages (0.49 us a page, F10) and done on the submitting
   thread; if M6 is high this is where time goes.
5. **Step B** depends on blocking address space during a `Map` and on the CPU never reading: both are behind
   a switch and a census.
6. **Queue waits** move a stall from the picture to the frame time. That is deliberate (no wrong pixels);
   M12 bounds it.
7. **Descriptor entries written as data** are compared page-wise; a title that rewrites all 27 MiB every
   frame would cost about 4 ms. The previous layer's counts (tens of tables a frame) suggest far less.

### 12.3 Order of building (the game keeps running after every step; each step has a switch back)

| Step | What | Depends on | Proves |
|---|---|---|---|
| 0 | Ledger, audit, exit report in both modules; `xmem_vram_test` with pattern (d); `XL_MEM_TRACE` | nothing | leaks show as numbers from the first day |
| 1 | xmem X1 + X2: section-backed pools, classes, range events, pinned book-keeping, title limit, governor | 0 | the title starts exactly as today, with `cls` in the log |
| 2 | Regions for pools: pin on the range event, address map with delta, binds by address in place; remove the `XMEM-COPY` path | 1 | buffers with zero copies; `binds_across_regions = 0` |
| 3 | `vram` classes, limit, reservation, grow ahead, deferred release, spill counters; committed and placed GPU-written textures in `RT` heaps | 2 | render targets with no per-object heap; I5 |
| 4 | Placed CPU-filled textures: records, owner table, layout cache, upload workers, staging, layer queue and fence, D10 | 3; `xg_xs` | first title textures; M4, M12 |
| 5 | xmem X4: reverse table, watch, dirty set, writing counts; journal consumer; re-upload on written / dirty / remapped | 4 | streaming without stale textures; I2 |
| 6 | xmem X3: deferred binding, `PAGED_SHARED`; the 185 MiB range in place; descriptor pages as data with the slot pool | 5; shader work for the index buffer | the 174 MiB buffer with zero copies; M6 |
| 7 | Slabs, mirror tiles, first-bind path, fence write-back | 5 | buffers in the alias reservation; M5 |
| 8 | Eviction with use tracking under pressure; conversion; `XL_VRAM_LIMIT_MB` tests in the harness | 4 | pattern tests under forced pressure |
| 9 | Reserved textures for partial and remapped large textures (D8.6) | 7, 8 | M10 says whether this is needed at all |
| 10 | Experiments, each one A/B: step B of the write-combined pool (M1 to M3), `WriteToSubresource` into textures on GPU upload heaps instead of staging + copy (F3b), tiles keyed by page (M9), lazy views by default [xmem] | 9 | |

Until step 6 the 185 MiB range runs as today (views of chunks; buffers there through the copy path of step 2's
predecessor or, from step 7, as mirrors). Until step 7 a bind into the alias reservation is counted as
unresolved, as today.

### 12.4 Other attempts at the same problem, and where this design differs

Read for what they found, nothing taken from their code.

**The archived layer (an earlier layer and its forks).** A thread watched title memory with the host's write watch
and copied what changed every frame (its notes: 3 to 11.5 ms for the watch, asked over 15 GB; 8 to 10 ms of
copies; 7 to 10 ms putting title bytes under GPU writes); host textures were a cache that filled the card (11 to 13 GB, thousands of
"no room" passes, waits of up to 228 ms for card memory); 30 GB private. Different here: no thread between
the title and the host; the class decides at allocation what is in place and what has an image; changes are
told by the journal and by one-shot protection, so the cost follows the number of changed pages, not the
size of memory; images exist only for bytes the title holds inside its own partition, so the card cannot
fill from caching alone; when memory work is late the GPU queue waits, not a thread.

**Revenge.** Did not get the game past its loader; nothing about graphics memory to compare.

**XCL** (`xl-scratch\refs\xcl`, `crates\xcl\src\gpu\uma.rs`, `tiling.rs`, `texture.rs`). Its model: the
title's graphics memory lies in "windows" at `base + k x 4 GiB`; *committed* windows are plain memory opened
as host heaps (in place, pinned); *sparse* windows are write-watched reservations whose bytes the GPU has as
tiles of a tiled buffer in video memory, kept in step; *view* windows give the GPU-only 24 GiB reservation
tiles on demand; translated shaders compute the window from the address themselves. It reports the same
host limits on another vendor's GPU (a heap must be below 4 GiB and over fully committed memory; about 0.5 s
to open 4 GiB), which makes F9 a property of the host rather than of one driver; it reports minutes of
tile-mapping stalls and gigabytes of tile pool when large 64 KiB-page heaps of a title were pulled into
sparse windows, and about 15 GB committed in a retail game's menus.
Where this design is the same: in place for committed memory, tiles in video memory for page-mapped memory,
4 GiB units (ours forced by F5 as well).
Where it differs, and why:
1. *Which memory gets which treatment* is read from the title's flags per range (D1), not from a layout of
   windows chosen by a switch; a range is never "pulled into" tiles as a whole.
2. *Tiles only for pages a buffer is bound in, made on demand, mapped in batches on a queue of the layer*
   (D7.3): the stall XCL describes is eager mapping of whole ranges at 100 us a call (F6).
3. *No write watch that is asked every frame*: the host's write watch costs time in proportion to the
   watched size; one-shot protection costs 4.5 us per page actually written (F10) and nothing otherwise.
4. *Textures are never tiles of a memory window*: they are host textures uploaded once per change (D8), so
   the texture pages of the title cost VRAM once, in the host's layout, not twice.
5. *Addresses are translated on the CPU at bind time* (D14) because our translated shaders bind resources by
   the title's root signature; XCL's shaders load from memory windows. The alignment rule in D14 keeps their
   way open for the loads that need it.
6. *The partition limit* (D13.1) bounds commit by the console's own number instead of by what the title
   happens to ask of a larger machine.

---

## 13. Appendix: the probes

`<workspace>\xl-scratch\memdesign` (outside every repository): `probe.cpp`, `micro.cpp`, `build.cmd`,
`build_micro.cmd`; the Agility runtime is beside them in `D3D12\`. Each test is one process (a removed device
does not spoil the next):

| Command | Facts |
|---|---|
| `probe caps` | F1, F2, tight alignment sizes |
| `probe gpuupload` | F3 bandwidths, F3b textures, `WriteToSubresource` |
| `probe steer`, `probe misc` | F3a (address steering), F3b (placement, clears and copies), F3c, F9 sizes and protection, F10 |
| `probe gucap` | F3 creation, `Map` and release times; total mappable |
| `probe tiles` | F6 for a reserved texture |
| `probe bigva <GiB>`, `probe far <GiB>` | F5 |
| `probe alias2` | F6 aliasing, `CopyTileMappings` |
| `probe tiles-gpuupload` | F4 |
| `probe create` | F7 |
| `probe upload` | F8 |
| `probe sections <n>`, `probe pin` | F9 |
| `probe dheap` | F11 |
| `micro` | F12 |

`probe alias` (the first version of the aliasing test) reports "DIFFERENT" because it uses tiles beyond 4 GiB:
it is the first sighting of F5, kept for that reason.

Not measured, and said so where it matters: sampling speed of textures on GPU upload heaps; MSAA on a 4
MiB-aligned GPU upload heap; unordered access through a buffer over a section heap (M7); tile-mapping calls
against a second, rendering queue (M5); de-tiling with the real layouts (M4); anything about the title's
streaming (M10).

---

## 14. Steps 0 and 1 as built (branch `mem2`, 2026-11-29)

### 14.1 What they deliver

| Piece | Where | How it is checked |
|---|---|---|
| The ledger (D16): rows by kind, objects / bytes now, made, destroyed, peak; title-driven rows (ranges and commit by class, pages, zombies, views, holds, heap blocks, homes: private, section, chunks, provided) and the layer's own (tables, cached tables, directory, page books, journal, commit maps, trace buffer) | `src\common\xl_ledger.h` (header-only, meant for `d3d12_xs` too), `xl_mem_ledger`, `xl_mem_ledger_baseline`, `xl_mem_ledger_leaks` | `xmem_test test ledger`: 200 cycles of pools, decommits, pins, pages, mappings, aliases, zombies and heap blocks (25,800 objects made and destroyed): every title row back to its baseline, process private +0.8 MiB, audit 0. The harness ends with `clean_end`: no `LEAK` line |
| The audit (D16 (d), (e) and more): views by walking the range tables = views; bound pages = chunk slots in use; ranges, reserved and committed bytes by class = the ledger; sections = the home row; the title's bytes = commits + pages + heap blocks | `xl_mem_audit` (retries while the tables change; `XL_MEM_AUDIT=1`: every 30 s) | after the stress test and every harness run: 0; in the game run (36 ranges, 161,364 views): 0 |
| The exit report: ledger in full, census of the title's ranges (class, flags, protection, page size, home: count, reserved, committed), budget line | `xl_mem_report`, DllMain at process exit (takes no lock of ours), and on request of the launcher | the game run below |
| `XL_MEM_TRACE=<file>`: every memory call of the title as a text line (addresses, sizes, flags, page-number runs) | xmem | `xmem_test test trace` (a child process) |
| Classes (D1) in every range, `xl_mem_info.cls` / `range_id`, the class in the log line of every `XMemVirtualAlloc` | xmem | `xmem_test test classes`: the title's ten kinds of allocation |
| X1: committed `SHARED_*` pools are one page-file section and one view (`xl_mem_info.range_section`); the title's decommit and commit there are book-keeping in a commit bitmap (pages of the range's size), `MEM_RESET` is nothing, `XMemVirtualQuery` reports the bitmap | xmem | `test sections`; the game: 22 sections, 4,652 MiB |
| X2: graphics ranges never straddle a multiple of 4 GiB; above 4 GiB they start on one | xmem `reserve_host` | `test classes`; the game: the 0.58 GiB pool moved from 0xDF6000000 (it crossed 0xE00000000) to 0xE00000000, the 6.1 GiB page reservation sits at 0xF00000000 |
| Range events (CREATED / SPLIT / RELEASING), `xl_mem_ranges` | xmem | `test events` (RELEASING while the memory is still readable and no longer in the directory) |
| `xl_mem_set_pinned` (whole section ranges only), `pinned_bytes` | xmem | `test sections` |
| The title's partition (D13.1) enforced for commits, pages (fewer, whole clusters) and heap blocks; `GameLimit` / `GameUsed` are it | xmem `charge` / `uncharge` | `test limit` (a child with `GULFSTREAM_TITLE_MB=256`) |
| The governor (D13.3): 4 times a second the system's commit headroom (levels 1 below 6 GiB, 2 below 3 GiB, 512 MiB hysteresis; level 2 refuses new memory), the process' commit, and the video memory budget, usage and non-local usage from `QueryVideoMemoryInfo`; `xl_mem_get_budget`, `xl_mem_report_commit`, `xl_mem_on_pressure`, `xl_mem_set_adapter` | xmem governor thread | `test budget` |

The game, `xlaunch --seconds 45` (Series X profile; the title got exactly as far as on main: the same 6,509 zlib
requests, 471 MiB out, the same 277 lines of the graphics module, no device removal, no nvlddmkm event):

| Class | Title's flags / protection | Page size | Ranges | Reserved | Committed | Home |
|---|---|---|---|---|---|---|
| CPU | 0x181 / 0x4, 0x1 / 0x4 | 64 KiB | 4 | 63.4 MiB | 63.4 MiB | private |
| CPU_PAGED | 0x21 / 0x4 | 64 KiB | 1 | 24 GiB | (pages) | placeholder |
| LAYER | 0x283 / 0x42404 (GPU uncached: fences) | 64 KiB | 1 | 64 KiB | 64 KiB | private |
| SHARED_CACHED | 0x183 / 0x22004 (coherent) | 2 MiB | 3 | 2,332 MiB | 2,332 MiB | one section each |
| SHARED_CACHED | 0x283 / 0x2004 | 2 MiB | 2 | 54 MiB | 54 MiB | sections |
| SHARED_CACHED | 0x7 / 0x22004 (below 4 GiB) | 64 KiB | 14 | 2.1 MiB | 2.1 MiB | sections |
| SHARED_WC | 0x283 / 0x2404 (GPU-optimal) | 2 MiB | 1 | 2,200 MiB | 2,200 MiB | one section |
| SHARED_WC | 0x3 / 0x2404, 0x7 / 0x2404 | 2 MiB, 64 KiB | 2 | 64.1 MiB | 64.1 MiB | sections |
| PAGED_SHARED | 0x27 / 0x1004, 0x1404, 0x8404, 0x2404, 0x2004 | 64 KiB | 5 | 185 MiB | (pages) | placeholders |
| PAGED_MIRRORED | 0x23 / 0x2004 and 0x2404 | 64 KiB | 2 | 6,236 + 3,392 MiB | (pages) | placeholders |
| ALIAS | 0x3 / 0x801 | 64 KiB | 1 | 24 GiB | 0 | address space |

After 45 s: 114,096 physical pages (7,131 MiB, in 3,566 chunks), 161,364 views of 64 KiB (54,321 map calls, 471.8 ms
in host calls), no alias call yet, 2,902 DirectStorage holds (all let go). **The title holds 11.57 GiB of its
13 GiB partition** (4,715 MiB committed, 7,131 MiB of pages, peak = now, nothing refused); process commit 5.6 GiB,
system commit 48.4 of 65.6 GiB (pressure 0); video memory: budget 14.85 GiB, this process 4.31 GiB, non-local
0.42 GiB. With the Series S profile (8,572 MiB) the title would be answered "fewer pages" well before this point;
whether it adapts as on a Series S is the next thing to try with it.

### 14.2 Decided while building (where the text above was unclear or did not fit)

1. **Order of the class rules** (D1): mappable comes before `LAYER`. The title's 174 MiB GPU-written buffer piece
   (0x80B00000, protection 0x8404) carries a GPU execute bit; by the table's first-match order it would have been
   `LAYER`, but it is page-mapped memory D6 wants as `PAGED_SHARED`. Mappable graphics ranges are `PAGED_SHARED`
   (up to 512 MiB) or `PAGED_MIRRORED` whatever their CPU access.
2. **Reserved-only graphics ranges with CPU access** (not in the table) are `SHARED_*` by their write-combine bit, in
   private memory (they are committed later, in pieces). Reserved-only without CPU access is `ALIAS`; the title's
   own placeholder for its descriptor heaps (flags 7, protection 0x1) is `ALIAS` until its pieces are taken.
3. **`GPU_ONLY` keeps host read-write private memory** instead of "address space only, no commit": the layer fills
   and reads such memory (uploads, read-backs) until the graphics module decides otherwise (the review's #14).
4. **Only section ranges can be pinned.** Pinned private memory refuses decommits and protection changes (F9) and
   has no commit bitmap; X1 exists so that this case does not arise. `xl_mem_set_pinned` refuses everything but a
   whole section range.
5. **Book-keeping granularity**: the commit bitmap counts pages of the range's own size (2 MiB for the pools); a
   decommit marks every page it touches (as the host decommits every 4 KiB page it touches), a commit takes whole
   pages again (as the console commits them). The title's protection changes go to the host as before (they work
   on a view; not intercepted).
6. **What the partition counts**: commits as the title made them (in a section, the host keeps more), pages the
   title has not freed (a zombie is the layer's), blocks of the default allocator's heaps (by `HeapSize`). `GameUsed`
   and `GameUsedPeak` are this number now (before: private commit + pages incl. zombies, no heaps); `GameLimit` is
   the partition minus what the title gave to the system, but the enforcement uses the partition alone (the title
   steers by `GameLimit`; refusing at a lower number would be refusing what the console grants). The default limit
   is 13,312 MiB (before: 13,500).
7. **The governor reads video memory once the graphics module names its adapter** (`xl_mem_set_adapter`, by LUID);
   before that xmem touches no DXGI at all (third audit #6: loading DXGI from the governor, one second in, lost the
   exit report of a process that ended at that moment: 8 of 12 children that ended 0.95 to 1.17 s after their first
   memory call; with the change 0 of 12). Until then the vram fields of the budget are 0.
8. **The baseline**: until the graphics module calls `xl_mem_ledger_baseline()`, the first periodic print (at 30 s)
   is the baseline and is printed in full with the census.
9. **The exit report under `xlaunch`**: `xlaunch` ends a run with `TerminateProcess`, under which no exit code runs.
   It now sets the named event `Local\gulfstream-report-<pid>` first and waits up to 3 s for `Local\gulfstream-reported-<pid>`;
   the governor writes the report, runs the audit and flushes the trace in between. (`LEAK` lines and a failing exit
   code of `xlaunch` make sense only for a title that gives its memory back; a running game does not: the harness
   checks the clean end, the game run checks the audit identities.)
10. **Journal kinds**: 8 is taken (`XL_MEM_PAGES_WRITTEN`); the kinds of X4 will be 9 (`CPU_DIRTY`), 10 (`MOVED`),
    11 (`WRITING`).
11. **Not built in step 1**: `xl_mem_backing2` (it belongs to step B / step 10), `xl_mem_shown_at`, the watch and the
    other X3/X4 calls; the graphics module's half of step 0 (`XsMemLedger`, `XsMemAudit`, `xmem_vram_test` in
    `src\d3d12_xs\test`): the memory module's half of pattern (d) is `xmem_test test ledger`.

### 14.3 What step 2 needs from the graphics module (`src\d3d12_xs`) (corrected after the third audit)

- At device creation: `xl_mem_set_adapter(luid.LowPart, luid.HighPart)` (the adapter the device is on), and
  `xl_mem_on_range(callback, context)` followed by `xl_mem_ranges(...)` for the pools that exist already (they are
  allocated before the device: D4.5). After the title's device set-up: `xl_mem_ledger_baseline()`.
- On `XL_MEM_RANGE_CREATED` of a range whose `range_section` is set (classes `SHARED_CACHED` / `SHARED_WC`): open a
  host heap over it (now `OpenExistingHeapFromAddress` over the view: `...FromFileMapping` leaked the section's
  commit past the process' end), one buffer over all of it, a region `host = title + delta` in the address map, then
  `xl_mem_set_pinned(base, size, true)`. Opening inside the callback is race-free (cost on the allocating thread);
  opening on a worker is allowed only if RELEASING of that `range_id` cancels or waits for the job (the worker uses
  a `DuplicateHandle` of `range_section` taken in the callback, and its `xl_mem_set_pinned(true)` is ordered before
  RELEASING returns).
- On `XL_MEM_RANGE_RELEASING` (the range has left the directory; memory, view and `range_section` are valid until the
  callback returns, also for a replaced piece of the title's placeholder since the third audit #1): drop the region
  from the address map and everything keyed by base or `range_id` synchronously (both can be reused the moment the
  callback returns), then close buffer and heap, deferred behind a fence if the GPU may still use them (report their
  commit with `xl_mem_report_commit` until then). Do NOT call `xl_mem_set_pinned(false)`: the pin goes with the range
  by itself (the call is refused there, silently since the third audit #5). Wait only for what finishes without the
  title, bounded, and not during process shutdown. The full contract (threads, locks, re-entry, start-up order) is
  `xl-scratch\xmem-audit3\CONTRACT.md`; `xl_mem.h` says the same in short.
- The title's protection changes inside a pinned pool are book-keeping in xmem (the host refuses `VirtualProtect`
  inside an address-opened heap's view): recorded, reported by `XMemVirtualQuery`, the view keeps its protection.
- Every heap of its own: `xl_mem_report_commit(XL_COMMIT_VRAM_HEAPS, +bytes / -bytes)` (and staging, readback).
- `xl_mem_on_pressure`: give spare blocks back at level 1 (it is called on the governor thread).
- One line each; the memory module needs nothing else for step 2.

### 14.4 Third audit (branch `mem3`, 2026-11-29): what changed

- The system's commit pressure never refuses a title request (coordinator: the title has no fallback and stops at its
  `int 3`); the partition is the only limit; inside it a request fails only where the host fails it (logged with the
  system's commit numbers). The governor's levels drive the layer's own give-back only.
- A replaced piece of the title's placeholder is given back to the host after RELEASING, not before (#1).
- A commit of committed memory is charged only for what is new, measured under the range's lock (#2).
- The audit trusts a pass only if no call that changes its books was in flight before and after and none entered
  meanwhile: per-thread entered/left counts (two plain stores per call, in the alias writers' slots), on virtual
  allocation and free, page allocation and free, heap blocks, and where a view comes or goes; `pages_now` is read under
  `g_phys.lock`; from inside such a call (a range callback) the audit is skipped at once (#3).
- Pins: the release takes the pin under the range's lock (#4); unpinning what is gone is silent, refusals are logged
  8 times (#5).
- No DXGI before `xl_mem_set_adapter` (#6). `xcrdapi` uses an unheld answer only for private memory (#7).
  `xl_mem_ranges` fills its own buffer and copies after the lock (#8). Short, refused and failed calls log a bounded
  number of lines, then count (budget line) (#9).
- Callbacks: callback and context are one pair; switching off waits for calls in flight on other threads (#10). The
  ledger's baseline is under a lock. The trace has two buffers and only the governor writes the file. A section pool
  recommitted after a decommit is not zeroed: `XMemVirtualAlloc` promises neither zeroes nor the old contents (SDK
  reference page), and the title partition does not zero.

## 14.5 Page-mapped memory (branch `pagemap`, 2026-11-29): measured, xmem side built, graphics side half-done (HAND-OFF; completed in 14.6)

### Measured (game, 45-50 s, XL_MEM_TRACE + XL_D3D_STATS=600; scratch `xl-scratch\pagemap\base1..3`)
- The title allocates pages in three batches only: 11,360 (0.20 s, flags 0x280), 2,960 (0.55 s, 0x280), 99,776 (2.0 s, 0x380),
  each consecutive page numbers. No page is freed in the run.
- PAGED_SHARED (185 MiB placeholder 0x80000000, five pieces): each piece mapped ONCE, in runs of consecutive pages, but
  not in address order (0x80B00000 -> 46400.., 0x82600000 -> 3c600.., 0x85500000 -> 3f500..): the 174 MiB buffer at
  0x80B00000 spans three pieces whose pages are not consecutive. So only storage BY ADDRESS (X3) makes it one host range.
- PAGED_MIRRORED 0xF00000000 (6,236 MiB): all 99,776 pages in one MAP call, in order; then 3,132 single-page aliases
  (CopyPageMappingsBatchX) from it into ALIAS (0xB40...). No GPU use of the range itself.
- PAGED_MIRRORED 0xE27600000 (3,392 MiB): fully mapped by 54,277 single-page MAP calls in 0.22 s with 10,773 distinct
  pages of the 11,360 batch (each at 1-9 addresses, mean 5: transient aliasing); 384 runs of consecutive (address, page),
  most >= 8 MiB. 128 placed buffers lie here.
- Scatter calls all go to CPU_PAGED (0x5xxxxxxxx). After 6.6 s: ZERO mapping calls (mapping churn per frame = 0; the
  title does not stream yet).
- GPU uses that find nothing (by use/class/range, new counters in xs_mem.cpp): binds 3.0/frame, CBVs 16,034 per 1,200
  frames (~13/frame), raw buffer SRVs 2,380: ALL in the PAGED_SHARED piece 0x80B00000; placed buffers 128 in
  0xE27600000; raw SRVs 2 in ALIAS.

### Decisions
- D7 (mirror tiles, one copy per change) is not needed for this title: its page runs are physically consecutive pages of
  big batches. Instead **page groups**: a batch of >= 256 pages is one section per 256 MiB (one view in the window at its
  chunks); every run of consecutive pages is consecutive bytes of one section = one host buffer range. Mirror tiles stay
  the fallback (not built).
- X3 as designed, simplified: a **range home** (one SEC_COMMIT section for the title's whole PAGED_SHARED placeholder);
  a page is ADOPTED (stored at its address) only at a mapping that is its first use (kVirgin): no copy, no move ever; a
  page used before stays where it is (adopt_refused). Cost: its own chunk/group slot stays committed unused
  (`home.shadowed`, 185 MiB here; retiring a fully homed group would give it back: not built).
- Translation stays at bind/view time (CPU timeline, applied at the mapping call); a remap under a live descriptor keeps
  the old storage (count it: not built yet).

### Built and committed (xmem, d8f4a18): groups, range homes, page_loc, xl_mem_info.home/home_offset,
xl_mem_on_home/xl_mem_homes/xl_mem_home_get, xl_mem_on_map (outside locks), ledger rows, switches GULFSTREAM_XMEM_GROUPS=0 /
GULFSTREAM_XMEM_HOMES=0. xmem_test test: 293,727 checks 0 failed (new: groups, homes, adopt_race); stress 10 s 0 bad.
Freeing 1 GiB of group pages: 0.4 ms (512 chunks: ~120 ms).

### HALF-DONE (WIP commit after d8f4a18): `src\d3d12_xs\xs.h` only declares the graphics side; the tree does NOT link
until these exist: `xs_vram.cpp` region_add(region, map) / region_slot / region_slot_set / region_grow / region_retire /
region_reap; new `xs_paged.cpp` (add to build_d3d12_xs.cmd) with paged::start/on_range/want/wait/region_hold/unhold/
frame/log/audit; xs_mem.cpp rows names for R_HOMES_PINNED, R_PAGED_REGIONS.
Plan for xs_paged.cpp (written out in the agent's notes, here in short): home table by xmem id; range homes pinned at
CREATED on a worker (OpenExistingHeapFromAddress on `view`, one UAV buffer), groups pinned lazily at the first use
(mem::unresolved -> paged::want; creation calls wait bounded via mem::pinned_region accepting kRegionPaged); under one
lock, on every map event and after every pin, walk the slots (xl_mem_query: home, home_offset) and keep regions =
runs whose host GPU address is consecutive in one opened home (grow at the end, retire the rest; refcount = slots +
placed buffers); RELEASING of a range clears its slots synchronously, of a home: regions out, queues_drain, release.
Also: buffer_view_fits / xs_list base_offset must use resource_buffer_offset (added to xs.h); CBVs in paged regions
must check their end; VB/IB sizes clamped to the region.

### Audit findings (xl-scratch\audit-gpumem\FINDINGS.md) assigned here: 4, 9, 11, 13 — NONE fixed yet.
- 4: xmem release_range (and the new group/home releases in chunk_finish / range_home_release): retry UnmapViewOfFile2
  on error 87 in 1 ms steps up to ~250 ms, then log and keep the view/section as a zombie the governor retries; keep the
  ledger row until it really goes. Test: repro_gpumem unmap 120 0 2, xmem_vram_test.
- 9: per-title-queue frame fences (signal only queues that executed since the last present, value = frame); reuse/free
  when every queue passed frame f+1: texture deferred_run, table_window reuse, region retirement.
- 11: xs_mem.cpp pin table: free the cancelled slot in the first critical section, de-dup by range_id inside queue_pin,
  release every match, try-acquire at shutdown. Test: repro_gpumem cancelrace.
- 13: region slots reused only after retirement (9) and written size-last (or a per-slot sequence).
Next after that: game runs (resolved/unresolved per frame, CBV/SRV counts, ledger, commit before/after, nvlddmkm), merge main.

## 14.6 Page-mapped memory, graphics side, as built (branch `pagemap`, 2026-11-29/30)

### What is built (`src\d3d12_xs\xs_paged.cpp`, address map in `xs_vram.cpp`, hooks in `xs_mem.cpp`)
- **Homes as heaps.** Every xmem home (page group, range home) is recorded from `xl_mem_on_home` / `xl_mem_homes`.
  Range homes are opened at once on a worker (the title's buffers live there), groups at the first use of one of
  their pages (lazy: of 7.1 GiB of groups the game used 966 MiB). Open = `OpenExistingHeapFromAddress` on xmem's view
  plus one placed buffer (UAV allowed) over all of it. A home's RELEASING (its last page went) waits for an open in
  progress, takes its regions out of the map, drains the title's queues (bounded; not at shutdown) and closes heap and
  buffer before xmem unmaps the view.
- **Regions = runs.** A region (`kRegionPaged`, `buffer_offset` into the home's buffer) is a run of 64 KiB slots of a
  PAGED_SHARED / PAGED_MIRRORED / ALIAS range whose pages are consecutive bytes of one opened home. It is made where a
  use finds nothing: a bind (`want`, the next bind resolves; no wait on a recording thread), a creation call (`wait`:
  the home opened if needed, bounded 3 s, the region built now). A run is found by `xl_mem_query` per slot outwards
  (bounded by the home's size, 256 MiB = 4,096 slots); a left neighbour that continues it grows (base and host address
  stay: safe for lock-free readers), a right neighbour is taken in.
- **Kept current by xmem's mapping events**: each changed slot is checked against its region (home and offset); a
  region one slot no longer matches leaves the map (made again at the next use). A range's RELEASING takes its slots
  out synchronously. Placed buffers are ranges of the home's buffer (`kHeapPool`, one reference) and HOLD their region:
  its record stays (out of the map if it must) until the buffer goes; a held region whose home went is an orphan.
- **Uses**: root CBV/SRV/UAV, VB/IB (sizes clamped to the region), CBV descriptors (the whole view, rounded to 256
  bytes, must lie in the region; finer than 256 bytes stays a null view, counted as before), raw buffer SRVs, buffer
  SRV/UAV descriptors and copies (`resource_buffer_offset`), placed buffers. Switch: `XL_PAGED=0`.
- **Address map (audit #13, and the region part of #9)**: a slot is written size-last, readers read the size first
  (`region_size`); a removed region's slot is reused only after the frame it was removed in retired
  (`frame_retired`), its base is never the free list's link. Texture deferred releases use `frame_retired` too (#9).
- **Pin table (#11)**: cancelled records freed in the critical section that finds them; de-duplication by range id
  and base inside `queue_pin`; every record of a range released; locks only tried at shutdown; audit: pending records
  = the pending count.
- **xmem zombie views (#4)**: an unmap refused with error 87 (a heap over the view not destroyed yet) is retried in
  1 ms steps up to 250 ms, then kept as a zombie view (row `home.zombie_views`, its section kept; a group's chunks and
  a home's id stay taken) that the governor retries 4 times a second; the title's release succeeds.

### Tests
- `xmem_vram_test` (PASSED, 0 failed checks): pattern (d) through a page group in a PAGED_MIRRORED range and through a
  range home with pages mapped out of order (buffers across the halves): 0 words wrong; four rounds of remapping 1 MiB
  pieces (32,000-38,000 remaps a round) while 3,000-4,000 dispatches read and write the range, exact afterwards; a
  release while a dispatch is bound and a placed buffer holds a region (1 zombie view while the buffer lives, 0 after);
  injected refusals: pool and group become zombies, the audit holds, both go (release took 250-265 ms); the map reuses
  no retired slot before its frame retired; handles 466 -> 466 across the pool threads; every title-driven row of both
  modules back at the baseline, both audits 0. Process commit: +0.0 MiB over the pool cycles; the first remaps under
  running dispatches grow ONE 32 MiB reservation that is not the layer's by 16-18 MiB once (rounds 2-4: +0.0 MiB, in
  any order; no ledger row moves); checked from there on.
- `xmem_test test`: 293,739 checks, 0 failed (new: `zombie_views`: pool, group, range home).
- The auditor's repros (`xl-scratch\audit-gpumem`, built against this tree in `xl-scratch\pagemap\repro`):
  `unmap 120 0 {0,1,2}`: 0 releases failed (before: 1 of 120 with gpu 2); `cancelrace 6 1500`: 9,000 pools, 0 releases
  failed (before: 5), handles +0, pending 0 afterwards (5,671 pins cancelled before their open).

### The game (75 s each, RTX 5080, `XL_D3D_STATS=600`; control = the same build with `XL_PAGED=0`)
| at frame 1,800 | XL_PAGED=0 | pagemap |
|---|---|---|
| binds by address resolved / unresolved per frame (cumulative) | 10.1 / 3.0 | 12.5 / 0.0 |
| root views on the zero buffer, draws run with zero root views | 1.0 / 1.0 per frame | 0 / 0 |
| CBV descriptors (run): translated / no host buffer / finer than 256 bytes | 18 / 23,612 / 32 | 3,317 / 0 / 19,304 |
| raw buffer SRVs: translated / no host buffer / not on an element boundary | 792 / 3,579 / 885 | 2,725 / 0 / 2,532 |
| placed buffers without a host buffer | 129 (128 in the 3.4 GiB PAGED_MIRRORED range, the 174 MiB buffer) | 20 (views spanning two page runs) |
| homes opened as heaps | - | 5 = 1,151 MiB (range home 185 MiB, 4 groups), 641 ms on the worker |
| creation calls that waited for a home | - | 5, 629 ms in all (start-up only) |
| regions | - | 64 built, 67 grown, 0 out of the map; 11,923 slot queries, 0.4 ms |
| mapping events after the device | - | 57,421 (160,151 slots), 0.05 us each on average |
| render thread, our functions per frame (frames 1,200-1,800) | 169-180 us | 148-173 us |
| frame times p50 / p99 | 33.35 / 34.25 ms | 33.35 / 34.15 ms |
| video memory: ours / non-local | 4.51 / 5.01 GiB | 4.50 / 6.14 GiB (+1.13 GiB: the opened homes count as non-local) |
| zombie views, device removals, nvlddmkm events | 0, 0, 0 | 0, 0, 0 |

System commit (the user's programs running: 21.4-22.1 GiB): before / 10 s after: -14 MiB (control), -641 MiB and
+144 MiB (pagemap runs of 75 s and 45 s): within the noise of the user's programs; no zombie view, `xmem audit: 0`.
The captured frames (`XL_CAPTURE`, 20-80 s) are black in both: the frame's one draw still runs a stand-in pipeline
(offline graphics pipelines are not translated yet); with paged memory on, that draw has its root views (none on the
zero buffer).

### What remains
- **Views across page runs** (20 placed buffers, 61 views): buffers of 4-50 MiB in the 3.4 GiB PAGED_MIRRORED range
  span runs whose pages are not consecutive. The fix that keeps zero copies is the host's own page table: a reserved
  buffer per range, tile-mapped (`UpdateTileMappings`) onto the opened homes' heaps at the title's page boundaries.
  Measure first whether a heap opened from an address can be a tile pool (if not: D7's mirror tiles).
- **CBVs finer than 256 bytes** (19,304 in 1,800 frames: most of the title's CBVs in 0x80B00000) and **structured
  views not on their element** (+1,647): the shader side (an offset beside the view, or raw views with the offset in
  the shader); the descriptor side cannot express them.
- **Group opening on the title's thread**: 4 waits of 126-215 ms at start-up (a creation call into a group not open
  yet). Opening a group at the first MAPPING of its pages into a GPU-visible range (on the worker, before the first
  use) would remove the wait; it would open all 25 groups of the 6.2 GiB mirrored batch (6.2 GiB pinned): measure first.
- A remap under a live descriptor keeps the old storage (counted as `remapped`); the title does not remap after 6.6 s.

### Audit of the merge (Fable, main 7ea65c7) and its fixes (branch `pagemap2`, 2026-11-30)
Findings and repros: `xl-scratch\audit-pagemap\FINDINGS.md`. Fixed, each with a test that failed before and passes now:
- **#1** the first bind after any completed mapping call resolved to the zero buffers (65,535 of 65,536 words wrong):
  a bind miss in page-mapped memory now makes the region of its run at once and uses it (`mem::bind_miss`), and a
  mapping event shrinks a region to the part before the changed slot (slots cleared first, size after) instead of
  removing it. Test: xmem_vram_test `audit pagemap #1` (0 wrong; 20 of 32 MiB stay in the map after a 1 MiB remap).
- **#2** a placed buffer of a released pool took the hold of an unrelated paged region that reused its map slot: the
  record keeps its offset in the host buffer and whether it holds a paged region (`range_set`, in the unused `Place`
  of a range resource); release and `resource_buffer_offset` never read the slot. Test: `audit pagemap #2` + control.
- **#3** a home's RELEASING (and the 250 ms unmap retry) ran inside an xmem stripe: releases reached under a stripe
  (`set_unit`, `xl_mem_alias`) are kept in a `Drops` list and finished after the stripe. Test: xmem_test
  `stripe_release` (a fault in the window waited 609 ms before, 0.0 ms now).
- **#5** the "+16-18 MiB" was our two 8 MiB zero buffers: made with the device now, ledger row `zero_buffers (layer)`;
  the harness's warm exception is gone (process commit since the paged tests: +17.7 MiB before, +0.5 MiB now).
xmem_test bench1 before/after: every path within noise (e.g. map 2.25-2.44 / 2.29-2.34 us, alias 0.016-0.018 /
0.020-0.026 us per call, both measured beside another agent's game run).

**Open (HAND-OFF, in this order):**
- **#4** a run that grew after its region was made is not extended by a use that STARTS inside the region
  (`xs_paged.cpp` `build` returns the existing region; `wait` then counts a span). Fix: in `paged::wait`, while
  `address + bytes` passes the region's end, `build(end)` (the left neighbour grows) and check again; the same before
  the VB/IB clamp in `xs_list.cpp` set_index_buffer / set_vertex_buffers (smallest separate helper in `xs.h`). Repro:
  `XL_TEST_AUDIT=span`. Count in the game how many of the 20 placed buffers / 61 views without a host buffer it is.
- **#10** `unmap_view` (xmem): every release of a pool/home whose heap a live placed buffer still holds costs the
  freeing title thread 250 ms; errors other than 87 become zombies retried forever. Fix: the RELEASING callee says
  "still held" (its `buffer->Release()` returned > 0) so xmem skips the retry and makes the zombie at once; on other
  errors log and drop the row.
- **#7** `xl_mem_homes` copies at most 256 but returns the full count: copy in batches of 256 into the caller's
  buffer. A group stays `kHomeGroup` from RELEASING until `home_give` (visible to `xl_mem_homes`/`xl_mem_home` during
  the callback and the unmap): take the description first, then set `kHomeMaking`, then emit RELEASING (groups and
  range homes alike).
- **#8** non-holding users of `mem::pinned_region` / `paged::wait` (`xs_device.cpp` create_cbv, raw SRV) use
  `region->buffer` after xs_paged's lock: AddRef it under the lock for the call (an out parameter), Release after.
- **#9** retired region slots are freed only at a present (`region_reap`): add the texture path's fallback (no present
  for 1 s while slots wait: drain the queues once, free the slots retired before the drain), e.g. from the opener
  worker with a 1 s wait timeout and a tick stamp per retired slot.
- **#6** `build` writes the map slots before growing the region (lock-free readers miss once; with #1 fixed that is a
  slow path, not an unresolved bind): grow first, then set the slots (left growth and the right merge).
- **#11** hardening: the map's size-last/size-first protocol relies on `/volatile:ms` and plain uint32 leaf stores:
  use `std::atomic_ref` for `Region::size` and the leaf entries (no behaviour change on x64; no failing test possible).

## 14.7 Step B, aliased targets, the VRAM owner (branch `vramhome`, 2026-11-29; hand-off before a reboot)

Done (commits e57bc28, 1e8046a; code in `src\d3d12_xs\xs_home.cpp`, xmem `provide2` / `xl_mem_set_backing2`):
- **Homes per class.** `SHARED_WC` pools of 256 MiB and more (the title's 2,200 MiB pool, 0x283 / 0x2404): a GPU upload
  heap, its mapping IS the title's CPU view, its one buffer the pool's region (`kRegionBar`). Smaller `SHARED_WC` (64 MiB,
  64 KiB): RAM sections as before (steering costs seconds, see below; the 64 MiB pool only holds the two presented
  textures, whose host textures are elsewhere). `SHARED_CACHED` (coherent, the CPU reads it): RAM (BAR reads 0.045 GiB/s).
  GPU-written targets in the `ALIAS` reservation: plain VRAM, tiles keyed by title page (below). No `GPU_ONLY` range in
  this title. xmem book-keeps provided ranges like pinned sections (commit map, protection runs; never on the host).
- **Steering the CPU address** (probes `xl-scratch\vramhome\steer.cpp`, `trace.cpp`): the kernel picks it inside
  `CreateHeap` (no user-mode call reserves it), first fit above the randomised bottom-up start B (1.2-2.5 TiB, above the
  title's 2^40 limit); when nothing fits above B it walks down in 2 GiB steps, milliseconds per failed candidate. Built:
  block every free stretch above the highest free 4 GiB window below 2^40 (each but its first GiB) for the duration of
  CreateHeap: lands exactly there (0xFF00000000), **6.1-6.2 s once per pool**. Measured alternative (not built): with
  bottom-up ASLR off for the title process (`PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_OFF` in xlaunch)
  B is ~3 GiB and blocking only the stretches below the hole lands it in **25-38 ms**; needs xmem to reserve the title's
  [2 GiB, 4 GiB) window at load first (host allocations then start low). That is the next step for start-up time.
- **Measured (xmem_vram_test, RTX 5080, GPU shared with other runs):** CPU writes into the VRAM pool 15-21 GiB/s (1 and 4
  threads; RAM pool 24-26); CPU reads 0.045 GiB/s plain, 0.38-1.2 GiB/s with streaming loads; GPU writes 42-633 GiB/s
  (VRAM pool) against 0.09 GiB/s into a RAM pool; budget: with `XL_VRAM_LIMIT_MB=1024` a 2 GiB pool stays RAM (counted
  SPILL), a 512 MiB one is provided; release while a dispatch writes it: fine; ledgers back to baseline, audits 0,
  process commit +0.0 MiB.
- **Aliased targets:** reserved textures (64 KiB undefined swizzle) over 64 MiB tile heaps; host tile i = title page
  (address >> 16) + i when 64 KiB aligned and inside the console size (xg_xs), else private. Test: four 4 MiB targets at
  0, 0, 4, 2 MiB use 128 tiles (not 256), the disjoint one keeps its texels; 200 clears of 4K RGBA16F: 3.55 ms over the
  arena vs 3.02 ms own memory (noisy, re-measure on an idle GPU); realisation 0.2-2.7 ms each. Discard on first use,
  DISCARD added to title barriers from UNDEFINED on aliased targets (direct lists). Not covered: MSAA, arrays with
  packed mips (fallback, counted).
- **VRAM owner:** `vram::in_use()` = GPU blocks + upload blocks + pool homes + target tiles; `limit()` = budget - 1 GiB
  (was 768 MiB); texture eviction and the provider check against it; per present (every 30th): usage above the OS
  budget counted as SPILL, non-local peak; log lines `d3d12_xs home:` in every counter report.

Not done / next steps, in order:
1. **Game run not made yet** (the PC's commit was at 172 of 178 GiB, other agents' games were running): run
   `xlaunch --seconds 60`, compare the ledger and `d3d12_xs home:` lines with main (VRAM 4.6 GiB, 66 dedicated target
   heaps 4.1 GiB), system commit before / 10 s after, nvlddmkm 153. Watch the 6 s steering at start-up.
2. Textures whose bytes lie in a VRAM pool would be de-tiled from BAR memory at 0.045 GiB/s: count them first
   (`xl_mem_query` kind `XL_MEM_BAR` in `texture_view`), then read them with a GPU copy to readback memory or de-tile
   on the GPU (D5.4). Same for xcrdapi: zlib's last stage writes straight into the destination and reads back from it
   (LZ77 window): for `XL_MEM_BAR` destinations it must inflate into scratch and copy (small change in
   `place_memory` / `out_for`). Until then a title that streams into the WC pool pays this.
3. M1 census (does the title's CPU read its WC pool): sampled no-access protection on the RAM section with
   `XL_WC_POOL=ram`; decides whether step B stays default.
4. Spill row in the ledger (now only counters + log), D5.3 (targets inside a VRAM pool placed on the pool's heap),
   faster steering (ASLR, above), merge main (the `pagemap` branch touches xmem and d3d12_xs too: rows enum in xs.h).
5. **AMD D3D12MA evaluation: not done.** The library is at `xl-scratch\refs\d3d12ma`; candidates are the layer's own
   heaps (vram blocks: first fit over 4 KiB units today; tile heaps: bitmap), not title memory. Measure its
   VirtualBlock (TLSF) against `xs_vram.cpp`'s Ranges on a replay of the game's placements before deciding.

### 14.7.1 In the game (branch `vramhome`, 2026-11-30): measured, built, decided

Runs: `xlaunch --seconds 60` with `XL_D3D_STATS=300`, RTX 5080, driver 621.14; A/B in the same build (`XL_WC_POOL=ram`
= pool in RAM). Logs and the replay tool in `xl-scratch\vramhome\runs`, `...\bench` (outside the tree).

| | pool in RAM (as main) | this branch |
|---|---:|---:|
| GPU blocks of our own (`vram.block.gpu`) | 67 heaps, 4,232 MiB | 10 heaps, 592 MiB |
| pool homes in VRAM / target tiles (arena heaps) | 0 / 64 MiB | 2,200 / 1,152 MiB |
| process video memory (DXGI usage) | 4,533 MiB | 4,182 MiB |
| pinned RAM (pools opened as heaps) | 4.54 GiB | 2.39 GiB |
| frame times p50 / p99 / max (paced 30 fps) | 33.35 / 34.2-34.7 / 37.5 ms | 33.35 / 34.3-35.6 / 37.7 ms |
| nvlddmkm events, audits, leaks | 0 | 0 |

- **Where the 4.1 GiB were** (census `video memory of their own`, by kind and title class): placed targets in
  PAGED_MIRRORED 290 (2,298 MiB) + UAV textures there 220 (505 MiB), targets in the WC pool 329 (~1.1 GiB host size),
  the rest small. The no-access reservation had ONE target. So the tiles keyed by title page saved nothing by
  themselves; what saves is (a) targets in the VRAM-homed pool on the pool's own tiles (329 targets, 664 MiB, zero
  extra memory; aliasing by page for free) and (b) targets in page-mapped memory keyed by PHYSICAL page: 44,906 pieces
  over 10,769 distinct pages (2,803 MiB of own memory for 673 MiB of the console's). Arena now: 1,065 targets, 59,665
  host tiles, 18,285 in use = 1,143 MiB, **2,586 MiB saved by sharing**; 100 fall back (D32S8 and 1D textures: no
  reserved resources on the host; MSAA). Rendering cost: 200 clears of 4K RGBA16F 3.27-3.45 ms over reserved tiles
  (arena or pool) against 2.77-3.17 ms own memory (+12-20 %, the reserved resource, not the upload heap).
  Not covered yet: a target whose pages the title remaps AFTER its first use keeps the tiles of the old pages.
- **Spill**: 0 in every run (process 4.2 GiB of a 15.2 GiB budget). Ledger row `vram.SPILL (beyond the OS budget)`,
  bytes beyond the budget now, one object while there is any; pools kept in RAM for the budget and tile heaps over the
  limit are counted in the `d3d12_xs home:` lines. d3d12_xs now answers the launcher's exit-report request
  (`gulfstream-reported-d3d-<pid>`, xlaunch waits for it), so counters, owner, ledger are in every run's log.
- **Placement (item 4, built)**: xlaunch starts the title with bottom-up ASLR off (`GULFSTREAM_ASLR=1` keeps it; image
  ASLR untouched); xmem holds the 2..4 GiB window free at load (without it the title's 185 MiB 32-bit range failed and
  it stopped at int 3); the provider takes xmem's own pick for the kernel's 2 MiB size and blocks only free stretches
  below it (none in the game). **Heap + buffer 44-58 ms (+ Map ~105 ms) instead of 2.6-4.1 s**, deterministic. The
  top-down steering (kept for processes with bottom-up ASLR) landed across a 4 GiB boundary in 2 of 4 runs until it
  used the 2 MiB size; even then not reliable.
- **Slow path (b), xcrdapi**: zlib into the BAR pool went from 5.42 to 211 ms/MB out and stalled start-up; BAR
  destinations now decode into scratch and are copied once (one field, one condition in `out_for`): 2.1-5.4 ms/MB.
- **Slow path (a), reads of the pool**: textures in the pool: yes (B3: swizzle mode 0 de-tiled at 66 MiB/s instead
  of 13.9 GiB/s). `home::in_bar` / `home::bar_read`: a GPU copy into a 32 MiB readback buffer from 128 KiB (192 KiB
  2.4 GiB/s, 512 KiB 5.6, 2 MiB 9.0, 8 MiB 10.5 GiB/s), streaming loads below (1.0-1.4 GiB/s), plain 0.045 GiB/s.
  Game: 52 GPU reads (7.8 MiB) + 2,708 streamed (87 MiB). Hooked in xs_texture.cpp `title_bytes` (branch tex2 must
  carry it: in its AT_PRIVATE branch, `if (home::in_bar(here))` gather that run with `home::bar_read` instead of
  reading in place) and in xs_pipeline.cpp for offline compute pipelines (their code lives in the pool; see M1).
  Next: de-tile on the GPU straight from the pool's region buffer (no readback at all) once xs_detile has a GPU path.
- **M1 census (item 3)**: `GULFSTREAM_XMEM_WC_CENSUS=32` with `XL_WC_POOL=ram`: 17,147 page samples (64 KiB, armed no-access
  for 100 ms) in 550 rounds: **CPU reads by the title 0**, by our modules 2 (both `xsb::program_offline` hashing cooked
  pipelines on title threads: fixed with the copy-out above), writes by the title 1, by xcrdapi 4, DirectStorage
  failures 0. **Decision: step B stays on by default.** The census does not see kernel or GPU accesses, and a
  read-modify-write counts as a write.
- **D3D12MA (item 6)**: replay of the game's 1,117 block placements (`XL_VRAM_TRACE`, live peak 3,159 MiB) with the same
  block policy: ours 50 ns per allocation (worst 1 us), D3D12MA VirtualBlock (TLSF) 332 ns (worst 28 us); same 55
  blocks, same peak. Synthetic churn of 1 M operations with the game's sizes: ours 213 / 65 ns (alloc/free, worst
  254 us), TLSF 1,032 / 63 ns (worst 1.7 ms); end 3,808 vs 3,744 MiB (TLSF 1.7 % tighter). Tile heaps are fixed 64 KiB
  tiles (bitmap), staging is a ring, descriptor windows are fixed slots: no general allocator is needed there.
  **Decision: not needed** (14,391 lines against ~110, slower on our pattern, no fragmentation gain worth it). Idea
  kept: if a block's free list grows long under churn, segregated size classes (TLSF's idea) on top of our list.
- **Found (branch commit, 2026-11-30; src\d3d12_xs\README.md "Process commit, measured")**: the growth not in the
  ledger was the driver's shader compiler (nvgpucomp64): 12-143 MiB per ordinary compile, but a few programs run away
  (8.7 GiB for one compute compile in 200 s, never ending); four at once held 13 GiB and exhausted the system's commit.
  Now one compile at a time may pass 512 MiB, and one that passes 1 GiB is parked and listed so no later start compiles
  it; the census (`XL_COMMIT_CENSUS`) breaks the process's commit down by owner. Graphics heaps are private address
  space of the process (so process commit); xmem's section pages are not.
- **Open (as it was)**: process commit at the end of a 60 s run varies between 10.9 and 24.4 GiB across runs of this branch
  (9.5 -> 23.2 GiB between 30 and 60 s in one run, also with `XL_PAGED_TARGETS=0`); the d3d12_xs ledger is flat, so
  it is not our rows: find the owner (driver allocations for reserved resources? pipeline builders?) with a
  `VirtualQuery` walk by allocation base before and after. And: the first `quick.cmd` of this work ran an empty
  compiler variable, which may have opened `xlaunch.cpp` in the user's editor once.

## 15. X4: CPU writes into pages under textures (design, 2026-11-30, branch `x4`; B1-B3 built on branch `x4b`, audited and fixed: 15.8; C1, C2 built, audited and fixed: 15.9)

Problem (README of `src\d3d12_xs`, "Open"): the intro video's decoder writes three R8 planes (Y 3840 x 2160, Cb/Cr
1920 x 1080, two sets) every frame through CPU views of pages that the GPU sees as placed textures in the `ALIAS`
reservation. (1) `resource_realize` gives such a texture an empty host texture; (2) nobody sees the CPU's writes.
This section settles (2) and names what (1) must hand over. It replaces the watch calls sketched in 11.1
(`xl_mem_watch_pages`, `xl_mem_dirty_take`, `xl_mem_shown_at`, `xl_mem_writing`): what is built is 15.2.

### 15.1 Measured for this design, and the decisions

Probe `xl-scratch\x4\wprobe.cpp` (outside the tree; RTX 5080, one thread, a 64 MiB section, 256 title-style views):

| | Fact | Consequence |
|---|---|---|
| W1 | A 64 KiB title view of a section can be made `PAGE_READONLY` (0 of 768 refused) while ANOTHER view of the same section is opened as a host heap; inside the heap's own view the call is refused (87) | pages in groups and range homes are watchable through the title's views; the layer's view never is, and needs no watch (the layer reports its writes) |
| W2 | One `VirtualProtect` over two adjacent views: refused (487). Per view: 0.66-1.82 us to arm; first write (fault, handler lifts 64 KiB, retry) 2.15-2.27 us | one call per view; the video: 191 pages = ~0.42 ms of faults on the writing threads, 0.13-0.35 ms of arming on a thread of ours, per video frame |
| W3 | A view mapped `PAGE_READONLY` cannot be raised to read-write (87) | a view of an armed page is mapped read-write and protected by a second call under the same stripe |
| W4 | `ReadFile` into a read-only view fails (998); the handler is not called | kernel writes need the announcement of D22 |
| W5 | `GetWriteWatch` on a section view: refused (87) | the host's write watch is not available for any page-backed memory |

**D18. Mechanism: a one-shot write watch by page protection, per 64 KiB, on the title's CPU views of pages under a
current CPU-filled texture.** Arming makes every title view of the page read-only; the first write faults once into
xmem's handler, which records "written by the CPU" for the physical page (journal kind 9), lifts that view and lets
the write run. Reads never fault. Not chosen: the host's write watch (W5; and its cost grows with the watched size);
a per-frame hash or diff (12-25 MiB read per video frame to learn what a fault says for 2 us a page, and forbidden by
the "no scan" rule); a "streaming" class that uploads known hot textures at every submission without a watch (it
uploads both plane sets twice a frame, 50 MiB, and cannot tell when the title stops; the watch costs only what was
written). 4 KiB granularity is not used: 16 faults a page for nothing, the upload unit is the subresource.
**D19. Where the re-upload happens: at the title's next submission, ordered on the GPU, never on a title thread.**
A write is only known to have BEGUN. The one point the layer sees at which a race-free title has finished writing
what its lists sample is `ExecuteCommandLists`. So a dirty record is re-armed, read and copied only there (a *sync
round*, on a thread of ours), at most once per submission; the submitting thread issues a ticket and makes its host
queue wait for it on the GPU (D10 extended, D21). No upload is started by the fault itself: that would chase the
writer (arm, fault, upload, arm ...). Bound: faults <= written pages x views x submissions (2 a frame in this title).
**D20. In place.** The copy goes into the record's existing host texture (no VRAM churn, descriptors untouched),
on our copy queue, AFTER everything the submitting queue was given before (a point on its `progress` fence) and
BEFORE the submitted lists (the ticket). That is the console's order (memory written before the submission is what
the lists see) and it keeps the host's rule that no queue writes a texture another queue is reading.
**D21. Tickets may be waited for before they are signalled** (a change to "wait only on a value already asked
for"): the signal is owed by our own sync thread, which never waits for the title; every round ends by asking the
copy queue to signal the ticket it began with (the highest issued by then; a later ticket starts the next round at
once), also when nothing was copied or a record failed. Bounded: after
`XL_SYNC_WAIT_MS` (default 100) the upload worker signals the ticket fence from the CPU, logs it, counts
`sync_forced` (a late texture, counted, instead of a hung queue).
**D22. Kernel writes are announced.** xmem patches the title's imports that let the kernel write a user buffer
(those present of `ReadFile`, `ReadFileEx`, `ReadFileScatter`; list them with `dumpbin /imports`) like
`VirtualFree` today: the wrapper counts a hit for every watched page under the buffer and lifts it before the call.
Our own modules write pages through the window (never protected) and report as today (`WRITTEN`, `PAGES_WRITTEN`).
**D23. What is watched.** Only pages named by the read of a CPU-filled texture record (15.2). Never: GPU-written
textures (render target, depth, unordered access: they have no record, `g_targets`); private memory (pools pinned as
heaps refuse protection, W1; pools in video memory have none): such records are counted `textures.unwatchable`
and behave as today. Whether the title's CPU rewrites pool textures after their upload is asked by a census first
(a diagnostic that re-hashes them on the worker, `XL_TEXTURE_POOL_CENSUS=1`), not designed for blind.
**I10.** When the read of a record begins, every page under it is armed and every title view of those pages is
read-only or is made so before its address is published. **I11.** A hit is journaled and counted BEFORE the
protection is lifted. **I12.** A record is `kCurrent` only if no kind-9 entry numbered >= its `read_epoch` names one
of its pages. **I13.** Arming is advisory: a wrong or stale page costs faults, never a missed write; so stale page
numbers need no lock. (I2 now reads: "... a journal entry or a watch hit naming its page".)

### 15.2 Data structures

xmem (`xmem.cpp`), all per physical page index, address space reserved with the page space, committed as touched:

| | Size | Content |
|---|---|---|
| `g_phys.rev[page]` | 4 bytes (1 MiB per 16 GiB of page space) | the title's CPU views of the page: 0 none; `address >> 16` (24 bits) for one; `kRevMore` + index of a node chain for two or more |
| rev nodes | 8 bytes each (`address >> 16`, next), 64 KiB slabs, free list | only for pages shown at 2+ addresses (this title: 10,773 pages x 5 at start-up = 430 KiB); bounded by views x 8 bytes; ledger row `watch.rev_nodes` |
| `g_phys.watch[page]` | 4 bytes | a count (16 bits: texture reads of the graphics module that name the page), `kArmed` (no write since the last arm), `kArming` (an add or end of this page is in progress: the per-page mutex of layer threads). The count is changed ONLY by add / end pairs: it survives a free of the page (I13), so no reset can race a late end. After the audit (15.8): a kernel-write count (7 bits, sticky at its maximum), `kPending`, `kWaiters`, `kPartial`; `kArmed` is cleared when the page is really freed |
| slot bits `kWatch = 1 << 26`, `kTitleProt = 1 << 25` | in the range table entry of each 64 KiB (also the 31 inner entries of a 2 MiB cluster view) | "this 64 KiB of a title view is read-only because of the watch" / "the title changed its protection itself: never armed" (15.5); both live and die with the view |
| `g_rev_locks[64]` | SRW locks hashed by page | guard `rev[page]` and its chain; leaf; no system call under them |
| `g_watch_hits` | one counter | goes up with every `kArmed` -> written transition |

A view enters `rev` in `materialize` (title mappings, lazy first touch, 2 MiB clusters: one entry per page) and
leaves in ONE new helper that wraps every `UnmapViewOfFile2` of a title view (`set_unit`, its roll-back,
`release_range`), so no path can forget; both run under the view's stripe. Aliases, lazy mappings without a view
and the layer's own views (window, groups, range homes, their zombie views) are not in it. A range home adopts only
virgin pages (no view, no hold), so an adopted page has no entry and no watch state, and storage never moves
afterwards: nothing here is keyed by where the bytes are. Exports (xl_mem.h):
```
XL_MEM_API size_t   xl_mem_watch_add(const uint32_t* pages, size_t count);   // count + 1 and armed; held pages;
                                                                             // returns with I10 true (how many)
XL_MEM_API void     xl_mem_watch_end(const uint32_t* pages, size_t count);   // count - 1; at 0 the views get the
                                                                             // title's protection back
XL_MEM_API uint64_t xl_mem_watch_hits(void);                                 // one load
// journal: XL_MEM_CPU_DIRTY = 9. address = the 64 KiB of the title view that was written (or of the announced
// buffer), page = physical page index, count = 1. One entry per page per arm, by construction (kArmed is cleared
// by one compare-and-swap); the reader coalesces per record.
```
`add` on an armed page is one compare-and-swap; on a written one it protects the views that lost `kWatch`. `end`
at 0 clears `kArmed` and lifts what is still protected. Both hold `kArming` meanwhile; a second caller yields.
`rev` is not exported (nobody else needs CPU addresses). Counters: arms, views protected / skipped (already
read-only, not read-write for the title), hits, secondary faults (a second view of a dirty page), views protected
at birth, title-protect hits, kernel-write hits, handler ticks (sum, max); ledger rows `watch.pages`, `watch.rev_nodes`.

d3d12_xs (`xs_texture.cpp`):
- **Page chains** (resolves the TODO "a page index"): `g_page_head[page]` (4 bytes, reserved for the page space,
  committed as touched) and pooled 16-byte nodes {record, page, next of the record, next of the page}; one node per
  (record, page) of the record's last read. Under `g_lock`. Ledger row `textures.page_nodes`; 2-3 thousand today.
  Each node holds one count on its page in xmem: a read makes the nodes of its page set and calls
  `xl_mem_watch_add` BEFORE it reads, and ends the nodes of the read before it afterwards, so a page under a live
  record never passes through 0, and add / end commute (no order between threads is needed). `PAGES_WRITTEN` and
  the lapped-journal case use the chains too.
- **Record**: `head` of its nodes, `dirty_seq` (sequence of the newest kind-9 entry over it), states `kDirty` (host
  texture older than the title's bytes; its dirty pages are NOT armed; costs nothing until it is shown) and
  `kSyncing` (owned by the sync thread). A read that ends sets `kDirty` if `dirty_seq >= read_epoch`, else
  `kCurrent`, whoever did the read.
- **Sync thread** ("xs texture sync", normal priority, sleeps on a condition variable): its own journal cursor (it
  reads only kind 9; the upload worker ignores kind 9), its own command list and allocator, scratch, hold list and a
  staging ring (`XL_SYNC_STAGING_MB`, default 32, an upload heap, reported as staging commit; space is reused when the
  copy fence passed it). `title_bytes` / `fill` take a context instead of the worker's globals; the plan cache gets
  a shared lock. `g_sync_fence`, `g_sync_asked` / `g_sync_done` (tickets), `g_sync_wanted` (bumped when a `kDirty`
  record gets a view or stays dirty after a round), `g_sync_seen`. The copy queue is shared with the upload
  worker: `g_copy_lock` (leaf) around execute + signal + `g_submitted`.
- **Step 1 of the green finding** (independent of xmem): an SRV of a placed texture in title memory without
  render-target / depth / unordered-access flags is made by `texture_view(desc_of(r), view with ResourceLocation =
  r->address, ...)`: record, tracked slot, null view until the worker's first upload; `resource_realize` makes no
  host texture for it. When such a resource is first the destination of a copy or resolve, it becomes GPU-written
  for good: the record's host texture moves to the resource (`texture_target_placed`), its nodes go, no upload ever
  again (counted `placed_cpu_then_gpu`). As a copy SOURCE it lends the record's host texture (counted; the read is
  ordered like any list's).

### 15.3 Lock order

xmem: `kArming` bit of a page (layer threads only, taken by compare-and-swap, waited for by spinning, a few yields,
then `WaitOnAddress`) -> stripe of a view's address (exclusive: arm (taken by `TryAcquire` with back-off), end, a view's
birth and death, the title-protect rule; shared: the handler, the kernel-read doors) -> `g_rev_locks` (leaf).
`g_phys.lock` is never held together with any of them; the page books write the watch word in one place only: a page
really freed loses `kArmed` (one `fetch_and`, as the handler may do at any time; a freed page's `rev` entry is empty
by then: no mapping is left).
- The **handler** (title thread, anywhere) takes one stripe shared and nothing else: loads, one `fetch_and` on the
  watch word and on the slot, `note`, one `VirtualProtect`. No allocation, no log (the governor reports), no call
  into another module, never waits on `kArming`. Several threads faulting on one view run it side by side.
- An **armer** holds a stripe exclusive across at most 8 `VirtualProtect` calls (views of one 2 MiB window), then
  lets go: a title thread mapping or faulting there waits <= ~15 us. It touches no title memory under a stripe.
- **Dekker pair** for a view born under an armed page: the armer stores `kArmed` (sequentially consistent), THEN
  copies the page's view list; a mapper inserts into `rev`, THEN loads the watch word and, if armed, protects its
  own new view and sets `kWatch` before it publishes the slot. At least one of the two protects the view; both do
  so only under that view's stripe.
- Contract (`xmem-audit3\CONTRACT.md`): X4 adds no callback; the journal is the only channel. Nothing of X4 runs
  under `g_dir_lock`, `split_lock` or `g_homes_lock`.

d3d12_xs: `g_drop_lock` -> `g_lock` as today; chains and states under `g_lock`; **no lock of the module is held
across `xl_mem_watch_add` / `end`** (system calls) or a host call; `g_copy_lock` is a leaf. The submission path
takes no texture lock: two loads, and with a ticket the queue's `submit_lock` for its point. In `RELEASING`
(contract 4) the records and nodes of the range go synchronously; their pages go on a list the sync thread ends
later (page indices are not keyed by the range; a count that outlives its record for a moment is I13).

### 15.4 One write -> upload cycle (the video; numbers per video frame)

0. State: plane set B is `kCurrent`, shown in descriptor slots, its 191 pages `kArmed`, their title views read-only.
1. Decoder thread writes the first byte of a page: fault. Handler: slot has `kWatch` -> clear `kArmed`; if it was
   set: `note(CPU_DIRTY, address, page, 1)`, `g_watch_hits++` (I11); then `VirtualProtect` of that 64 KiB to the
   title's protection, clear `kWatch`, continue. ~2.2 us, once per page; later writes cost nothing. A second view
   of the page stays read-only until it is written (a secondary fault: lift only).
2. Render thread, `ExecuteCommandLists` on queue Q (hook moved into `sync_execute`'s entry): `h =
   xl_mem_watch_hits() + g_sync_wanted`; unchanged since `g_sync_seen`: nothing (the cost outside videos: two loads).
   Changed: under Q's `submit_lock` take a point `v` on `Q.progress` (the last value if nothing was given to Q since,
   else one `Signal`); `T = ++g_sync_asked`, store (Q, v) for T, wake the sync thread. Then for every submission:
   if `g_sync_asked > Q.sync_waited` and the ticket fence is behind, `Q.h->Wait(g_sync_fence, T)`. The lists follow.
3. Sync thread, round for `T = g_sync_asked` (read first): (a) journal to its end: each kind-9 entry -> the page's
   chain -> records: `dirty_seq`, `kCurrent` -> `kDirty`; records with live slots (and those `g_sync_wanted` named)
   form the round. (b) Per record, under `g_lock`: `kDirty` -> `kSyncing`, busy range set (a `RELEASING` waits as
   for the worker); then without locks: `read_epoch = xl_mem_epoch()`; hold its pages (`title_bytes`);
   new nodes and **`xl_mem_watch_add(held pages)`**; de-tile from the window pointers into the staging ring;
   record `CopyTextureRegion` into the record's host texture; unhold. (c) `copy_queue->Wait(Q.progress, v)`;
   execute; `Signal(g_fence, ++g_submitted)`; `Signal(g_sync_fence, max(T, forced))`. (d) Under `g_lock`: the new
   nodes replace those of the read before (`xl_mem_watch_end` for the old ones, after the lock); each record
   `kCurrent`, or `kDirty` again and `g_sync_wanted++` if a write landed since `read_epoch` (the title wrote
   during the submission: its race; the next submission repairs it; counted `dirty_during_read`).
   (e) `g_sync_done = T`; again at once if `g_sync_asked > T`.
4. GPU: Q's earlier lists -> our copy (12.4 MiB) -> Q's lists of this submission. The render thread never waited.
   A record too large for the ring, with a missing page or failing in (b) leaves the round for the upload worker's
   queue (asynchronous as today, counted `sync_fallback`); the ticket is signalled all the same.

### 15.5 Failure modes

| Failure | Prevented by |
|---|---|
| A write between "armed" and "read" is lost | epoch, then arm, then read (I10, I12); `kArming` makes two armers of one page take turns, so "already armed" means every view is protected |
| Torn upload (write during the read) | the page faults again -> entry >= `read_epoch` -> `kDirty` -> repaired at the next submission; never silently current |
| Upload chases the writer; fault storm | nothing is armed outside a read, reads of dirty records happen only in sync rounds (D19); N threads on one page: <= N faults, one entry |
| A view appears or is exchanged under an armed page | protected at birth under its stripe (Dekker pair); W3 leaves ~1 us in which the new view is writable before its address is published: a write there races the title's own mapping call |
| The title's `VirtualProtect` on a view | `title_VirtualProtect` in a mappable range, under the stripe: every armed page shown there counts as a hit, `kWatch` is cleared and the units get the slot bit `kTitleProt` until the view dies: a view the title protects itself is never armed (`xl_mem_watch_add` returns how many pages are fully watched; the others are counted with the unwatchable); then the host call. A write fault on a view without `kWatch` goes to the title as today |
| Kernel write into a read-only view (W4), or into a page while it is armed again (audit X4 #1/#2) | D22 as fixed: every `NtReadFile*` of the process (kernelbase's and kernel32's imports from ntdll) marks the interval: before the call the pages its buffer shows get a kernel-write count (under the stripe, so an arm sees it or is lifted), watched views are lifted; while a count is not 0 no view of the page is armed and add leaves it un-armed; when the call returns the count goes back and a counted page gets one entry numbered after the kernel finished. A read that returns pending: its pages keep the count and get `kPending` (never armed again, reported not fully watched; counted `kernel_pending`, expected 0: the title streams through DirectStorage, which writes the window) |
| Kernel writes that do not pass `NtReadFile*` | NOT covered: socket receives (`recv` / `recvfrom` / `WSARecv`: AFD through `NtDeviceIoControlFile`; the title imports WS2_32 by ordinal), `WinHttpReadData` over a socket, IoRing reads, other direct ntdll callers. Into an armed view they fail as W4; the title receives network data into its own heap, not into pages under textures |
| Host queue waits for a ticket nobody signals | D21: every round signals the highest ticket; CPU signal after `XL_SYNC_WAIT_MS`; the copy queue's own wait is on a value Q was already asked to signal; no cycle (Q waits for T, T's copies wait for v, v precedes Q's wait) |
| Copy queue writes a texture another queue samples | the copy waits for Q's point; other title queues busy at that moment are counted (`sync_other_queues`), not ordered (the console orders nothing there either) |
| Deadlock in the handler | one shared stripe, no other lock, no allocation; armers and mappers touch no title memory under a stripe; the layer's own reads go through the window, which never faults |
| Page freed and its index reused while counted | xmem never resets the count, so no reset can race a late `end`; the free clears `kArmed` (audit X4 #3), so the new owner's views are born writable and pay no fault, and an unannounced kernel write into the fresh memory works. `FREED(s)` makes the graphics module end the page's nodes of records with `read_epoch < s` (a record that read the new owner keeps its node) |
| Remap of the `ALIAS` slot under a texture | as today (`ALIASED` / `MAPPED` -> re-upload); the read replaces the nodes: new pages are counted and armed before they are read, old pages end after it |
| GPU-written texture gets watched or uploaded | no record, no node (D23); a CPU texture that becomes a copy destination turns GPU-written for good (15.2). The GPU writing page bytes in place through a paged region is not seen by any watch (limit; the title would have to sample as a texture what it wrote as a buffer) |
| Journal laps the sync cursor (32,768 entries) | every record with nodes -> `kDirty`, counted |
| Leaks | nodes, rev nodes, watch counts in both ledgers; audits: sum of `rev` entries = title view bytes / 64 KiB; sum of xmem's counts = nodes of the graphics module + its end list; `kWatch` only on a view of a counted page; a page at count 0 has no read-only view (sample by `VirtualQuery`) |
| Debugger attached (`xlaunch --debug`) | every hit is a first-chance exception through the debugger (ms): measure without it; `XL_TEXTURE_WATCH=0` arms nothing (the switch back: textures as before X4) |

### 15.6 Implementation steps, in order, with the tests that prove each

Steps A and B touch different modules and can be built side by side; C needs both. Audits by a fresh Fable agent
after B2 (handler, Dekker pair, stripes) and after C2 (tickets, fences, states).
- **A (d3d12_xs): step 1.** Placed CPU-filled textures through `texture_view`. Test `xstest --cpu-texture`: a placed
  R8 texture in an `ALIAS`-class reservation over mapped pages, filled BEFORE its first view, sampled, read back
  exact; a render-target twin at the same address gets no upload; the copy-destination conversion. Game: the green
  frames of the video become a still picture (first upload only): proves the half.
- **B1 (xmem): reverse map.** (BUILT, branch `x4b`, 15.8) `rev`, nodes, the unmap helper, ledger row, audit identity. Tests `xmem_test test
  rev`: random map / remap / unmap / scatter / 2 MiB clusters / lazy views / range release / range homes / page
  groups with the audit after each round; `stress` 10 s with the audit: 0. `bench1` before / after: map and unmap
  within noise (2.25-2.44 us).
- **B2 (xmem): watch.** (BUILT, branch `x4b`, 15.8; the Fable audit is next) Watch word, `kWatch`, add / end, handler branch (before its `VirtualQuery`), kind 9, hits,
  the title-protect rule. Tests (`xmem_test test watch*`): one page at two addresses + an alias: a
  write through view 1 = 1 fault, exactly one entry (page, address), second write 0 faults, view 2 = 1 secondary
  fault and no entry, reads 0 faults, bytes right through the window; re-arm; `newview` (a view mapped after the arm
  faults); `remap` (the address shows an unwatched page: no fault; mapped back: fault); `free_reuse` (an index
  freed while counted comes back armed: one fault, one entry; after its `end`: none); `pairs` (add / end from 4
  threads in any order: counts end at 0, no view left read-only); `cluster` (one page of a 2 MiB view); `lazy`
  (GULFSTREAM_XMEM_LAZY=1); `title_protect`; `storm` (16 threads, one page: <= 16 faults, 1 entry); `race <s>`:
  4 writers on 256 pages, an armer loop (add, copy through the window, compare with the copy of the cycle before,
  end: a page that changed without a kind-9 entry in between is a failure) and a remapper: 0 failures, audit 0. Negative: never-armed pages never fault; after `end` no fault and
  no read-only view; a fault on an address the title protected itself still reaches the title's handler.
  `xmem_vram_test`: a page in a group whose home is opened as a heap, armed (W1 in the real module).
- **B3 (xmem): kernel writes.** (BUILT, branch `x4b`, 15.8; after the audit: the `NtReadFile*` doors, not import wrappers) Import wrappers (D22). Test `watch_kernel`: `ReadFile` through the patched import
  into an armed page succeeds and leaves one entry; the host's own call fails with 998 (documents W4).
- **C1 (d3d12_xs): (BUILT, 15.9) chains, arm before every read, end on drop / eviction / release;** `kDirty` handed to the
  upload worker's queue (correct, unordered, a frame late): behind `XL_TEXTURE_WATCH`. Tests (`xmem_vram_test`,
  texture block): write after upload -> exactly one re-upload, bytes exact; two records over one page both
  re-upload; eviction and `RELEASING` leave `watch.pages` and nodes at the baseline; 10,000 create / view / write /
  release cycles: every row back, audits 0; a record in a pinned pool is counted unwatchable and no protect call
  is made (counter).
- **C2 (d3d12_xs): sync thread, tickets, ordering, D21's bound.** (BUILT, 15.9) Test `xstest --cpu-video [frames]`: three placed
  R8 planes x 2 sets as the title makes them (pages, CPU views, `CopyPageMappingsBatchX`), a writer thread fills
  the back set with the frame number before each submission, a YCbCr pass samples it, the target is read back:
  600 frames, every frame the pattern of ITS frame (0 stale, 0 torn); reports faults, entries, tickets, GPU waits,
  bytes and sync latency per frame. Variants: single-buffered (the sampled set is rewritten each frame); a writer
  that straddles the submission (only convergence is checked: exact one frame after it stops, `dirty_during_read`
  > 0); `XL_TEXTURE_WATCH=0` must FAIL the test (the control); `XL_TEXTURE_TEST_STALL_MS` on the sync thread:
  `sync_forced` = 1, no hang, uploads go on; writes under a render target or UAV texture: 0 faults, 0 arms.
- **D: the game** (15.7), then the README files; the "Open" entry of the green frames closes.

### 15.7 Measurement plan (report every number; a bold condition falsifies a decision)

- `xmem_test bench watch` (no GPU): arm per view with 1 and 5 views a page; fault round trip; both again with 8
  threads spinning in the process, each measuring its own stolen time (the TLB shoot-down of every arm): **if an
  arm steals more than ~2 us from every running thread (0.4 ms per video frame per core), arming is the cost to
  attack** (one view per run of consecutive pages in xmem, so that one call arms a run); handler ticks of a fault
  that is not a watch hit, before / after.
- `xstest --cpu-video`: per frame faults (expect 191), kind-9 entries (191), arms, tickets (<= 2), ticket cost on
  the submitting thread in us (p50, p99, max: two loads without a hit; one or two host calls with), GPU waits and
  their ms, sync latency from ticket to signal asked (p50, p99; **above 3 ms at p99 the round is too slow for a
  busy GPU: de-tile with two threads, or one round per plane**), bytes synced per frame against 12.4 MiB (**above
  2x, the back set is uploaded while it is being written: then pick the round's records by their last table bind,
  `bound_frame`**), `dirty_during_read`, `sync_fallback`, `sync_forced` (0).
- The game, `xlaunch --seconds 75` with the intro video, `XL_D3D_STATS=300`, A/B against main and against
  `XL_TEXTURE_WATCH=0`, never under `--debug`: `XL_FRAME_DUMP` of video frames (planes not zero on the host, the
  pass's output not (0, 135, 0)); the same per-frame counters during the video and after it (after: faults, tickets
  and synced bytes per frame ~0; **a steady fault rate outside videos names CPU-written textures to look at before
  anything else is tuned**); handler time by thread (sum and max per frame: whose frame time pays); render thread in
  our functions per frame (157-184 us on main: the same without hits); frame times p50 / p99 / max during and after
  the video; views protected at birth, title-protect hits, kernel-write hits, `title_async_reads_watched`,
  `textures.unwatchable` (count and MiB), `placed_cpu_then_gpu`; ledger rows and both audits at exit; process and
  system commit before / 10 s after; nvlddmkm events.

### 15.8 Steps B1-B3 as built (branch `x4b`, 2026-11-30)

**What is in `src\xmem\xmem.cpp`** (section "X4", before `materialize`): the reverse map (`g_phys.rev`, `RevNode`
chains in 64 KiB slabs, `g_rev_locks[64]` hashed by page), the watch word (`g_phys.watch`), `view_born` (called by
`materialize` for every title view: title mappings, lazy first touch, `xl_mem_pin`, clusters with one entry per page),
`title_view_unmap` (the one place a title view goes: `set_unit`, used by `release_range` and its own roll-back),
`watch_lift` (handler, title-protect rule and kernel announcements share it), `view_arm` (one view under its stripe,
validated: I13), `xl_mem_watch_add` / `_end` / `_hits` and `xl_mem_get_watch_stats` (all counters of 15.2), the handler
branch in `on_fault` before its `VirtualQuery`, journal kind `XL_MEM_CPU_DIRTY = 9`, the title-protect rule in
`title_VirtualProtect`, the import wrappers `title_ReadFile` / `ReadFileEx` / `ReadFileScatter` (D22), ledger rows
`watch.pages` and `watch.rev_nodes` (title-driven: `xl_mem_ledger_leaks` checks them at a clean end), the audit
identities (walked reverse-map entries = title view bytes / 64 KiB = the counter; pages with a count = `watch.pages`;
`kWatch` only on a view of a counted page; a sample of up to 256 writable title views asked of the host by
`VirtualQuery`: none read-only; removals that found nothing: 0), and an end line `xmem watch (end): ...` when anything
was watched. The title imports only `ReadFile` of the three (dumpbin of the title: no `ReadFileEx`, no
`ReadFileScatter`, and no `VirtualProtect` at all, so the title-protect rule is reachable only through a DLL's or a
future import).

**Tests** (`run\xmem_test.exe`; all at Idle priority on the user's PC, RTX 5080 / 9800X3D):
- `test` (everything): 294,382 checks, 0 failed (main: 293,746 + the X4 tests); the existing tests run with the new
  audit identities in every `xl_mem_audit` they call (thousands of passes): 0 mismatches.
- `test rev`: 8 rounds x 3000 random operations (single maps, runs from a page group, scatter over a CPU range and a
  PAGED_SHARED range with its range home, unmaps, 2 MiB clusters, one page at three addresses, aliases, frees while
  mapped, range releases with views inside), audit after each round: 0; round 0 holds 570 entries for 477 views
  (35 MiB) with 466 nodes; back to 0 entries / 0 nodes. The same 4 rounds in a child with `GULFSTREAM_XMEM_LAZY=1` (views
  made by reads): 0 failed.
- `stress 10`: 206 M calls, 8.5 G reads, 0 bad, audit 0 at the end, reverse map 0 entries.
- `bench1` (map / unmap / exchange of one page, us, three runs each): before (main 3959060) map 2.33 / 2.30 / 2.66,
  unmap 2.84 / 2.75 / 2.83, exchange 2.46 / 2.32 / 2.34; after B1 2.26 / 2.34 / 2.30, 3.03 / 3.06 / 2.69,
  2.52 / 2.42 / 2.54; after B2/B3 (five runs) map 2.30 / 2.33 / 2.64 / 2.29 / 2.29, unmap 2.84 / 2.92 / 2.88 / 2.70 /
  2.79, exchange 2.36 / 2.99 / 2.32 / 2.77 / 2.33. Medians unchanged within noise (map 2.30 -> 2.30, exchange 2.34 ->
  2.36, unmap 2.83 -> 2.84); the PC was in use.
- `test watch` (all of B2): `watch_basic` (one page at two addresses in two stripes and an alias: reads 0 faults, a
  write through view 1 = 1 fault and exactly one entry (page, address), a second write 0, view 2 = 1 secondary fault
  and no entry, bytes right through the window, re-arm, two ends, alias not in the reverse map; arm 0.61-0.81 us a
  view, write fault round trip 2.58-3.27 us, handler max 0.7-1.6 us), `watch_newview`, `watch_remap`,
  `watch_free_reuse`, `watch_pairs` (4 threads x 3000 add / end in any order with a writer: 54,207 adds, 48,114 arms,
  7,445 hits; counts end at 0, every view writable, 0 unbalanced), `watch_cluster` (one page of a 2 MiB view, also a
  cluster view born armed), `watch_lazy` (child, `GULFSTREAM_XMEM_LAZY=1`), `watch_title_protect`, `watch_storm` (16
  threads, one page: 1-5 faults, 1 entry), `watch_race` (5 s dense: ~2,000 cycles, 14-16 M writes, ~1 M remaps,
  ~0.5 M entries, ~0.8 M faults, ~30 k views born read-only: **0 failures**, audit 0; 3 s sparse writers (each page
  ~16 writes a second, so a missed write would not be covered by a later one): ~5,600 cycles, **0 failures**;
  `xmem_test race 5 control` ends the counts BEFORE the add with a 1 ms gap: 1,124 failures found, so the check sees a
  missed write), `watch_neg` (never-armed pages never fault; after `end` no fault and no read-only view; an end without
  an add is counted and changes nothing; the title's own protection still faults into the title's handler).
- `test watch_kernel` (B3): `ReadFile` through the patched import into an armed page reads, leaves exactly one entry,
  0 handler calls; the host's own `ReadFile` into the read-only view fails with 998 and never reaches the handler (W4).
- `xmem_vram_test` (paged block (a)): a page of a page group whose home the graphics module opened as a host heap,
  armed through the title's view: view 0x2 (read-only), 1 entry, hits +1, writable after the end (W1 in the real modules).
- The game: three 60 s runs in a row (`start.pad`, `XL_CAPTURE`, normal priority; the PC in use): x4b reached the
  subtitle menu at 51 s (lit) and showed black at 61 s (the screen after the script's A); a CONTROL in the same tree
  with main's `xmem.dll` and a second x4b run both showed the known green video frame at 40-60 s. Progress varies with
  the load from run to run (1,662 / 1,461 / 1,179 frames), not with the module. In all three: the title's `ReadFile`
  import patched (1 place), nothing armed (no `xmem watch` end line), `xmem audit: 0 mismatches` at exit with the new
  identities, process commit 8.62 / 8.44 (control) / 9.17 GiB, nvlddmkm events 0.

**Deviations from 15.1-15.6** (each minimal; why):
1. `rev` holds the view's address >> 16 in 31 bits, not 24: title views are below 2^40 today, but the field costs
   nothing to make cover the whole user address space, and a view above 1 TiB would otherwise be unwatchable.
2. `rev` and the watch words are committed with the page books (2 MiB per 16 GiB of page space, resident as touched),
   not "committed as touched": the handler reads the watch word and must not fault on it.
3. The nodes' free list has its own leaf lock (`g_rev_pool_lock`), never held with a rev lock; a node is taken BEFORE
   the rev lock (a slab commit is a system call), and the insert lets the lock go and retries if it needed more. If no
   node can be had at all, the mapping fails (`ERROR_NOT_ENOUGH_MEMORY`, the view is unmapped) rather than make a view
   the watch cannot see.
4. The watch word has a fourth field, `kPartial` (the last arm left a view unwatched: title-protected or refused), so
   that add's one-compare-and-swap fast path can still answer "fully watched".
5. The Dekker pair is ordered by the page's rev lock (the mapper inserts under it, then loads the word sequentially
   consistent; the armer sets `kArmed` with a locked instruction, then copies the list under it), not by a bare fence.
6. In `watch_lift` the order is: `kArmed` cleared and the entry written (I11), `VirtualProtect` back, THEN `kWatch`
   cleared, so a second faulting thread that finds `kWatch` clear finds the view writable (its retry succeeds) instead
   of reading a read-only view as the title's own protection.
7. The title-protect rule also lifts a watched view before the title's host call (a refused call, e.g. 487 over two
   views, must not leave a read-only view nobody lifts) and marks every view the call covers with `kTitleProt`, not only
   watched ones; the host's `*old` is then the title's protection.
8. `end` at 0: `kArmed` cleared first (a view born from then on stays writable), then the lifts, then the count 0, so
   the audit's "kWatch only on a view of a counted page" holds at every quiet moment.
9. A lazy view whose first touch is a write pays two faults (the view is made read-only at birth, then the watch fault).
10. `xmem_test test watch_race` holds a per-slot lock while a writer writes a second view, as a race-free title does
    while it maps that address (15.5 accepts the ~1 us between a view's birth and its protection as the title's race);
    without it the check would count that accepted window.
11. Counters are exported as `xl_mem_get_watch_stats` (15.2 lists them, not their export).
12. The kernel announcement returns after one load until the first page was ever armed (the game today), and skips
    stretches of a buffer outside title ranges by the directory, not per 64 KiB.

**For the audit after B2** (Fable): the handler branch with concurrent armers on one stripe (shared vs exclusive), the
Dekker pair through the rev lock, `view_arm`'s validation of stale reverse-map entries, the fast paths of add / end
(`kArmed && !kArming` => every view protected, with a born view whose protect was refused), the set_unit roll-back
rewriting the inner entries of a cluster, `kernel_write_announce`'s lock-free pre-scan, and system calls under
exclusive stripes in `title_protects`.

**Fixes after the audit of B1-B3** (Fable, 2026-11-30: 0 critical, 3 major, 8 minor; findings and repros in
`xl-scratch\audit-x4\FINDINGS.md` and commit d097a6e; fixed on `x4b` the same day):
- **#1 + #2 (major; a kernel write is an interval)** One mechanism, as proposed: a kernel-write count per page in the
  watch word (bits 24-30, sticky at 127), `kPending`. `kernel_write_begin` (before the call): under the stripe of each
  2 MiB window of the buffer (shared), every 64 KiB that shows a page (not only watched ones) gets count + 1 and is
  recorded (page, address), then a watched view is lifted. `view_arm` (arm) and `view_born` leave a view of a page
  with a count alone; add then clears `kArmed` again before `arming_give` (its fast path also requires no count, no
  `kPending`). `kernel_write_end` (after a call that did not return `STATUS_PENDING`): count - 1 for exactly the
  recorded pages (no re-resolve: a remap during the read cannot decrement a page nobody incremented); at 0 a page
  with a watch count OR an add in progress (`kArming`) loses `kArmed` and gets one `CPU_DIRTY` entry + hit. Pending:
  the counts stay, `kPending` is set, a counted page gets its entry at once; every later add reports the page not
  fully watched. Deviations: (a) **one entry per kernel write, at its end**: the lift at begin clears `kArmed` but
  writes no entry (the audit kept the begin entry too; it is numbered before the kernel writes, so it can never
  explain a change a reader sees during the write, and two entries per read broke "one entry per page per arm");
  (b) an add in progress counts like a watch count at the end (an end between the add's check and its count + 1
  would otherwise leave the page un-armed with no entry: a later CPU write would be lost); (c) the repro's check was
  too strict for any design: a copy that overlaps a long read sees changed bytes before the write is done. The test
  now checks each change once every read that had started by the end of that copy has returned (an entry >= the
  epoch of the copy before must exist by then); the original timing counted not-yet-finished writes as missed.
- **#3 (major; one door)** The doors are patched lower, once: `NtReadFile` and `NtReadFileScatter` in the import
  tables of **kernelbase.dll** (both imported by name from ntdll.dll on this host, Windows 11 build 26300, checked
  with `dumpbin /imports`) and **kernel32.dll** (imports `NtReadFile` itself too): 3 slots. `patch_import` takes a
  module and the DLL name. The title's `ReadFile*` import wrappers are gone (kernelbase covers them). The host's
  functions are called through `GetProcAddress(ntdll)`. Not covered (15.5): socket receives (AFD by
  `NtDeviceIoControlFile`), IoRing, direct ntdll callers (mswsock imports `NtReadFile` from ntdll itself). A page
  really freed (`phys_release_locked`) loses `kArmed` (`freed_disarmed`); `watch_free_reuse` now expects the new
  owner's views born writable, no fault, no entry.
- **#4** `view_born`: a refused protect clears `kArmed` (entry + hit if it was armed) and sets `kPartial`
  (`born_refused`); `Views` reports a cut list (`views_cut`) and add counts the page not fully watched.
- **#5 (measured, then the back-off)** The handler's clock starts at its entry (dispatch and the stripe wait are in
  `handler_ns_*` now); faults in title ranges that waited > 20 us for their stripe are counted with their time
  (`stripe_waits`, `stripe_wait_ns`). Measured in `xmem_test test` (watch_race: 4 writers, an armer and a remapper on
  256 pages): 812,372 watch faults, 4.5 us mean, 376 us max from entry; 39,676 stripe waits > 20 us (mostly behind
  the remapper's exchanges, which is the design's "wait for that call"). The game arms nothing yet, so the question
  "does the title suspend threads inside the handler" is for step D. Built anyway, as asked: add takes a stripe with
  `TryAcquireSRWLockExclusive`, 24 tries with a growing pause (~70 us in all); if it stays taken the view is left
  alone (`kVBusy`), the page un-armed and written now (entry + hit), so the reader repairs it next round
  (`arm_backoffs`: 52 in that run). Deviation: `end` still waits for its stripe (a view must not stay read-only under
  a page whose count went to 0; the audit named the armer only).
- **#6** `arming_take`: 64 pauses, 8 `SwitchToThread`, then `kWaiters` + `WaitOnAddress` (10 ms bound against a lost
  wake); `arming_give` clears `kWaiters` in its compare-and-swap and calls `WakeByAddressAll` only when it was set
  (`arming_waits`: 1,761 in `test`). xmem links `synchronization.lib`.
- **#7** `watch_lift` returns false on a refused protect and keeps `kWatch`; the handler lets the store retry (a
  thread-local count per 64 KiB, no lock) and after 8 refusals in a row clears `kWatch` and gives the fault to the
  title (`lift_retries`, `lift_given_up`; logged by the next add, outside the handler). `on_fault` saves and restores
  the thread's last-error value around everything it does.
- **#8** The title-protect rule runs in two passes: lift before the host's call (deviation 7 stands), `kTitleProt`
  only after the host succeeded. Deviation: a view an armer protected between the passes (it has `kWatch` again) is
  lifted, counted as written and given the title's new protection over the part the call covered, so the title's
  protection wins whichever came first.
- **#9** The node space (`g_rev_nodes`, 128 MiB reserved) is released with the books on unload; on an unload with
  title memory alive every `kWatch` view gets its protection back before the handler goes (no lock: as the rest of
  that branch).
- **#10(a)** At the first add xmem logs where its vectored handler stands (walking the list from the handle
  `AddVectoredExceptionHandler` returned to ntdll's list head; bounded, under `__try`): `xmem_test`: 0 before, 0 after.
  (b) and (c) are open (step C/D).
- **#11** See #5; `async_reads_watched` is replaced by `kernel_pending` plus `kernel_calls`, `kernel_pieces`,
  `kernel_done_dirty`, `flight_skips`, `flight_stuck` (`xl_mem_watch_stats`; end line `xmem kernel reads (end)`,
  written always).
- Test hook: `xl_mem_test_inject(XL_MEM_TEST_FAIL_PROTECT, n)`: the next n protects of the watch fail (87).

**Tests after the fixes** (Idle priority; the PC busy with another agent's game run and shader batch at times):
- `xmem_test test audit_x4`: the auditor's four repros 28 of 28 checks (7 failed before), plus `audit_x4_refused`
  (#4, #7: born writable + 1 entry; one refused lift retried, the store lands, last error kept; refused every time:
  7 retries, then the title's `__except` gets the fault) and `audit_x4_free_disarm` (#3): 42 checks, 0 failed. Kernel
  race (3 s): cached 192 reads, 0 refused, 48,717 page changes, 0 missed; unbuffered 191 reads, 0 refused, 12,381
  changes, 0 missed; `fread` into an armed page reads 64 KiB with 1 entry; the refused title protect leaves the page
  fully watchable. Under heavy load from other jobs one run made only 3 reads in 3 s (the check `reads > 10` failed
  then; 0 refused, 0 missed).
- `xmem_test test` (everything; the audit tests are now part of it): 294,426 checks, 0 failed, LEAK lines 0, audit 0.
  `watch_race` 5 s dense: 2,186 cycles, 13.8 M writes, 1.06 M remaps, 0 failures; 3 s sparse: 0 failures. `unload`:
  the second copy took 16,717 MiB of address space and kept 0 KiB after its unload (the node space went with it).
- `stress 10`: 200 M calls, 6.9 G reads, 0 bad, audit 0, reverse map 0 entries.
- `bench1`, three rounds alternating with main's build (us; another agent's Idle shader batch running): map 2.32 /
  2.37 / 2.51 (main 2.70 / 2.28 / 2.46), unmap 1.42 / 2.87 / 3.07 (main 3.14 / 2.76 / 3.24), exchange 2.34 / 2.38 /
  2.79 (main 2.35 / 2.89 / 3.00): within noise.
- `build.cmd` (Idle): everything built; xshader_test, rt_test, input_test, sound/acphal/xapu/chad tests, xstest (all five
  variants, the `--cpu-texture` control fails as it must), xcrdapi_test, detile_test passed; **`xmem_vram_test` did not
  pass**. Runs of `xmem_vram_test --cycles 3` with this branch's modules (11:00-11:06, nothing else on the GPU):
  3 of 6 ended in a **TDR in step B** (DXGI_ERROR_DEVICE_HUNG in ExecuteCommandLists, nvlddmkm event 153 at 10:57:18,
  11:05:00, 11:05:19; one of the three with the `NtReadFile` doors off, `GULFSTREAM_XMEM_KREADS=0`), 1 failed 2 checks
  in the paged churn (`table UAV` words 0 after "churn and dispatches again", still wrong in "dispatches alone"; doors
  on), 2 passed (one with the doors on, one off). Controls: the same test exe with the pre-fix `xmem.dll` (merge
  1a08a6f) passed 1 of 1; main's own `xmem_vram_test` (tree `xl-lost`, main 23a9a66) passed 2 of 2. The doors are
  not the cause (0 kernel reads over title pages in every run, a TDR with them off); whether the fixes or chance cause
  the step-B hang is OPEN: GPU runs were stopped after the second burst of events (CONTRIBUTING.md), so the 60 s game run
  of this task was not made. A 30 s run started by mistake before (10:41, no pad script) showed the doors patched
  ("NtReadFile/NtReadFileScatter in kernelbase/kernel32 in 3"), and no nvlddmkm event.

**Open for step C** (beyond 15.6): FIRST the `xmem_vram_test` step-B TDR above (offline: debug layer / DRED on step B,
then A/B of each fix against 1a08a6f's module with several runs each, before any game run of this branch); the graphics module must treat "not fully watched" (title-protected, refused,
cut list, `kPending`) as unwatchable for that record; a page with `kPending` is never armed again until a completion
path exists (a later step if `kernel_pending` is ever not 0); socket receives stay uncovered; #10(b) `VirtualQueryEx`
of the title sees `PAGE_READONLY` on a watched view and #10(c) the handler's stack need (measure once, 15.7); log the
handler's position in the game run that first arms; measure `stripe_waits` and `arm_backoffs` with the video playing
(finding 5: does the title suspend a thread inside the handler).

### 15.9 The step-B hang settled; steps C1 and C2 as built (branch `x4b`, 2026-11-30, afternoon)

**The `xmem_vram_test` step-B TDR is not X4's.** After merging main (texture sweep, gates, translator 19), alone on the
GPU with `XL_D3D_DRED=1`: x4b's `xmem.dll` 3 of 3 passed (build run, two more), a main-level control (the `commit`
tree's binaries, d80a9e2) 1 of 1 passed, 0 nvlddmkm events. The three hangs of the morning (10:57:18, 11:05:00,
11:05:19) all fell inside another agent's 240 s game runs (`xl-scratch\lost\run-base.log` until 10:57:49,
`run-fix1.log` 11:02-11:06), and their logs say why: the layer's VRAM limit at step B was 1,811 / 1,793 MiB instead of
14,185 (`VRAM held now 512 of 1811 MiB`: the game held ~12 GiB) and the pool's `Map` took 0.0 ms instead of ~30. A
pool the OS keeps in system memory turns step B's 1 GiB of GPU writes in one list into seconds (GPU writes to system
memory measure 0.09 GiB/s here): a TDR. The 08:43 hang on main-level code was the same pattern under parallel load.
Fix (test only): step B is skipped with a line when the layer's VRAM limit is below 4 GiB (`XsTestCounter
("vram_limit_mb")`). The x4b runs today: step B 121-337 GiB/s into the VRAM pool, PASSED.

**C1 (`src\d3d12_xs\xs_texture.cpp`, "page chains").** `PageNode {record, page, next_rec, next_page}` (16 bytes,
pooled, 64 MiB reserved, committed in 64 KiB steps, ledger row `textures.page_nodes`), chain heads by physical page
(16 MiB reserved, committed per 16,384 pages), and an end list. The reads of the upload worker and of the sync thread
take a `ReadCtx` (holds, runs, scratch, the layout library's buffer, a plan cache each, list and staging window; the
worker's globals before). `title_bytes` holds every page, then `watch_begin`: the read's nodes into the chains under
`g_lock`, then `xl_mem_watch_add` without any lock (I10: the caller took the epoch before); a record with a run that
has no page (private memory, an alias of it) or with pages not fully watched (`add` returned less: title-protected,
refused, cut list, `kPending`) is not watched (counted `textures.unwatchable`, count and MiB) and behaves as before X4.
When the read ends (`watch_finish`, under `g_lock`) a filled, fully watched read's nodes replace the record's; every
other node goes. `drop_host` and `record_free` take a record's nodes out of the chains (eviction, the sweep, journal
unmaps, range releases, the move to a GPU-written resource all pass through them); their pages go on the end list and
`ends_flush` ends them in xmem from the worker or the sync thread, never under a lock of the module and never on a
title thread. An `XL_MEM_CPU_DIRTY` entry (`cpu_dirty`) walks its page's chain: every record learns `dirty_seq`; a
current one whose read began before the write becomes `kDirty` (C2) or goes back to the worker's queue (C1 alone,
`XL_TEXTURE_SYNC=0`). A read that ends with `dirty_seq >= epoch` ends `kDirty` (I12). Also: reads stop at the plan's
`texel_end`, and the never-mapped last page of a texture that ends inside it is read as zeros (the video's luma:
3840 x 2160 R8 in 4 KiB tiles is 127.5 pages, the title maps 127; not for a texture's first page).

**C2 (the sync thread, "xs texture sync").** As 15.4, with these deviations (each for the audit):
1. The copies are NOT ordered by a GPU wait of our copy queue on the submitting queue's `progress` point. Every title
   queue waits for the newest ticket, and this title hands values between queues inside a frame (branch gates: the
   compute queue's `Wait(fef8)` is satisfied by list 25 of the direct queue's batch): a GPU wait on the compute queue's
   point would make the direct queue's submission wait for its own later write. A ticket's point is the queue's last
   FRAME point (everything before its last present; no wait there depends on a later submission), waited for by the
   sync thread on the CPU before it executes a copy, bounded by `XL_SYNC_WAIT_MS / 2` (late: counted, copied anyway).
   For a race-free title that is the order that matters: it writes a texture only after the GPU work that read it is
   done (on the console the GPU reads the same memory). No GPU queue of ours ever waits on a title queue.
2. The rounds signal a copy fence of their own (`g_sync_copy_fence`, values never predicted), not the worker's
   `g_fence`: a record's `sync_ready` is exact for its deferred release (`kAfterSync` while its round is being recorded;
   patched under `g_lock` when the round has executed; drops meanwhile wait for it).
3. The staging ring (`XL_SYNC_STAGING_MB`, 32) is two halves; a round that fills its half executes those copies and
   goes on in the other half (the straddling writer dirties both plane sets: 24 MiB a round). Only a record larger than
   a half goes to the worker (`sync_fallback`).
4. The journal is drained again before (d), so a write that began during the round's read leaves the record `kDirty`
   at once (`dirty_during_read`) and bumps `g_sync_wanted` (the next submission takes a ticket).
5. Tickets keep the point queue's fence referenced (`AddRef`) until their round; a ring of 64 (overwritten: counted
   `tickets lost`). A submission takes a ticket when `xl_mem_watch_hits() + g_sync_wanted` moved (one CAS decides who).
6. D21's bound: the upload worker (`sync_force_check`, every <= 4 ms) signals the newest ticket from the CPU when the
   fence has not reached a ticket asked `XL_SYNC_WAIT_MS` (100) ago, but only when every signal asked of the GPU so far
   has run (so no lower value can land after it); the sync thread signals `max(T, forced)`.
7. `XL_SYNC_TEST_STALL_MS` (not `XL_TEXTURE_TEST_STALL_MS`, which already stalls the worker's first batch) makes the
   first round sleep before its signal.
`texture_sync_before_execute` (`xs_queue.cpp`, before the target waits and `sync_execute`): two loads and a compare
without a hit. `kDirty` records are shown as they are (stale) and pushed to the dirty list by a view or a tracked copy;
eviction, the sweep and journal unmaps leave `kSyncing` records alone; a range release waits for the sync thread's read
(`g_sbusy`) as for the worker's. Counters: the log's three `d3d12_xs textures X4` lines (watch, sync with p50 / p99 of
the ticket cost and of the latency ticket -> signal asked, xmem's watch statistics).

**Tests** (RTX 5080; `build.cmd` runs all of them):
- `xstest --cpu-texture` case 5: R8 512 x 264 = 2.5 pages, 2 mapped: uploaded once, the 4,096 texels of the missing half
  read 0, the rest exact; negative: its second page missing: 0 uploads, null view; that page mapped: uploaded, exact;
  negative 2: a 4-page texture without its last page: 0 uploads. 41 checks, 0 failed (control `XL_PLACED_CPU_TEXTURES=0`
  still fails).
- `xstest --cpu-watch` (C1): a CPU write after the upload: 4 faults, exactly 1 re-upload, exact; two records over the
  same pages: both re-uploaded (2), exact; a texture in a pinned pool: unwatchable 1, arms 0; the sweep and a range
  release: page nodes and xmem's counted pages back to 0 (a record armed: 4 nodes); 10,000 create / view / CPU write /
  slot-reuse cycles (0.6 s; 691 re-uploads, 101 rounds): page nodes 0, counted pages 0, ledger audit 0. 35 checks, 0 failed.
  (Eviction shares `drop_host` with the sweep; this title never evicts: heap-indexing root signatures.)
- `xstest --cpu-video 200 <mode>` (C2; the planes as the title makes them: 3 x 2 sets, 382 pages, one CPU view,
  `CopyPageMappingsBatchX`; 64 x 64 samples per plane per frame against the value of ITS frame, normal priority):
  double: 0 stale, 0 torn; per frame 191 faults, 191 entries, 191 arms, 1 ticket, 1 GPU wait, 1 round, 12.0 MiB synced,
  frame (write + submit + GPU + read-back) p50 5.3 ms / p99 6.5 ms, latency ticket -> signal p50 1.9 ms / p99 2.6 ms;
  single: the same (p50 1.7 / p99 2.3 ms); straddle (the writer never stops): exact at the first submission after it
  stops, `dirty_during_read` 382, 24 MiB synced per frame (both sets: the "above 2x" case of 15.7, see open); stall:
  forced 1, no hang, 0 stale frames; target: CPU writes under a render target's pages: 0 faults, 0 arms. Control
  `XL_TEXTURE_WATCH=0`: 60 of 60 frames stale: FAILS as it must. 600 frames (build.cmd, Idle priority): 0 stale.

**A second cause of the scrambled video, found in the game: the title's texture layout was dropped.** The resource record
did not keep `D3D12_RESOURCE_DESC::Layout` and gave UNKNOWN back (to the texture path and to the title's `GetDesc`),
so the planes, made with an explicit swizzle mode, were de-tiled in the layout library's default mode: the first game
run with C2 showed the video's colours as a woven pattern of 64-row stripes. `Resource::layout` (12 bits beside a
20-bit `region`; `layout_code` keeps the PC values, the console's `0x100 + mode` and the bank rotation) fixes it.
`xstest --cpu-video 4 pattern` writes every texel its own value through the layout library at the title's plane
sizes: exact.

**The game** (`ingame.pad`, 150 s, captures every 2.5 s, alone on the GPU, normal priority; `xl-scratch\x4c`):
- game1 (C2 without the layout fix): no green frame left (captures 28-73 s: green 6 % of the pixels instead of 100 %),
  but the scrambled pattern above; no nvlddmkm event.
- game2 (with it): the intro video, the legal screens and the loading art show real pictures (captures 18-89 s: 0 %
  green, 0 % violet; looked at). During the videos (frames 300-900): 147 watch faults per frame (88,200 hits), ~9.7 MiB
  re-uploaded per frame (records re-uploaded 2,172 = 5,962 MiB by frame 900), 0.57 tickets per frame, 1 GPU wait per
  ticket, rounds 2.9 ms on average, latency ticket -> signal p50 2.35 ms / p99 25 ms, forced 0, sync_fallback 0, ticket
  cost on the submitting thread p50 0.6 us / p99 1.7 us; frame times p50 33.35 ms, p99 34-122 ms (max 196 ms) as on
  main; handler 808 ms over 88,183 faults, most 48.6 ms (one fault). Video memory at the end 13,848 of a budget of
  14,280 MiB; process commit up to 18.7 GiB (the pipeline compiles of the world load), system commit 54.7 of 65.6 GiB.
- game2 ended at ~140 s, in the world load after the prologue, with `DXGI_ERROR_DEVICE_HUNG` ("found in a fence's
  value"; nvlddmkm 153 at 13:11:20, :23, :26). DRED was not on in that run; no further run was made (CONTRIBUTING.md). Not
  shown to be X4's: the same phase hung on main in branch gates' verification run (~122 s, DRED: a page fault at
  GPU VA 0 in a compute list of the world load; open there), and a fence wait of a title queue on a ticket does not
  time out the GPU (only GPU work does); game1, without the layout fix and the round bound, got through that phase. The
  next run of this branch must have `XL_D3D_DRED=1` and compare the hang's list with the gates finding.
- In the world load the watch re-uploads textures the title's CPU rewrites under live descriptors: by 130 s 51,000
  records and 10 GiB (game1), rounds of 29 ms on average, latency p99 0.86 s (the title's queues waited for it). game2
  bounds a round to the ring (32 MiB; the rest goes to the next submission: 621 records deferred). Those textures are
  most likely dead (memory reused); the selection by use is the next step (this title indexes heaps, so `bound_frame`
  gives no per-texture signal: a descriptor-write signal is needed).

**Open after C2:** (1) the world-load hang above, with DRED; (2) which dirty records a round takes (shown is not used:
see the world load); (3) the handler's long faults (most 48.6 ms in game2, 477 ms in game1; stripe waits > 20 us: 134 =
720 ms in game1): an armer holding a stripe while the title faults, measured but not yet attributed; (4) the Fable
audit of C2 (the list in the d3d12_xs README, "X4 C1 / C2").

**After the audit of C1 / C2 (Fable, findings in `xl-scratch\audit-x4c\FINDINGS.md`: 2 critical, 5 major, 9 minor; fixed on
branch `x4fix`, 2026-11-30).** In order of severity; each with its test (`xstest --audit-x4c`, `--x4fix <case>`, all in
build.cmd) and what fails without it (a control switch, or the same test run against the modules before the fixes,
`xl-onehome2` f0e24bf = main without this branch).
- **#1 + #2 (critical), one rule.** A sync round never takes a record whose upload by the worker is not executed AND
  published: `!t.shown || t.ready > g_submitted` keeps it in the dirty list (`left until the worker published them`);
  the worker's flush, publishing a `kDirty` record that waits in the list, bumps `g_sync_wanted`, so the next submission
  takes a ticket for it (no empty rounds meanwhile). Belts: the flush (and the late-batch path) also publishes `kSyncing`
  and `kStale` records; a round's end publishes a complete record that is not shown. `--audit-x4c` 53 checks, 0 failed,
  also with `XL_SYNC_TEST_STALL_MS=300` (finding 1's interleaving); the old modules: 2 failed.
- **#3 (major), no queue drain under `g_lock`.** `deferred_run` (under `g_lock`, never waits) only sets
  `g_drain_wanted`; the upload worker drains after it let the lock go, and never while a ticket is outstanding
  (`skipped while a ticket was outstanding`); entries made before a drain that got through go at the next run
  (`g_drained_ticks`). The deferred table grows (2^20 entries reserved, 64 KiB commits) instead of draining when full;
  past that it counts the entry abandoned (a leak counted, not a stall). `--x4fix drain` (a ticket held 2.5 s by a
  stalled round, a released texture waiting without presents): longest view on the title's thread 0.08 ms, drains skipped
  96, the release freed after the ticket; old modules: 1,509 ms.
- **#4 (major), frame points.** `frame_point` stores, under the queue's submit lock, the newest ticket asked with its
  point (`Queue::point_ticket`); a ticket carries both; a round waits only for points with `point_ticket <=` the ticket
  done before the round (later ones depend on a submission that waits for this round: skipped, counted).
  `--x4fix points` (two tickets of one queue in one held round, a frame point between): skipped 1, late 0, round < 300 ms;
  control `XL_SYNC_POINT_ALL=1`: late 1, the round waits the 500 ms bound.
- **#5 (major), D21's bound.** (a) Every GPU signal of the ticket fence is followed by a signal of `g_sync_sig_fence`
  with its count; a CPU force happens only when every GPU signal asked so far has landed (comparing values let a queued
  GPU signal of T land after a force of T + 1), else it waits for it (`refused while a GPU signal was queued`); the
  round signals `max(T, forced)` as before: the fence is monotonic. (b) The bound is the thread "xs ticket watchdog"
  (normal priority, asleep on an event every ticket sets, then on the fence with the time left of the oldest ticket).
  `--x4fix watchdog` (worker busy 1.5 s, round stalled 1 s): the queue waited 112 ms, forced 2, a monitor saw the fence
  go back 0 times in 18.6 M samples; control `XL_SYNC_WATCHDOG=0` (the check on the worker): 1,016 ms, forced 0.
- **#6 (major), classes (consistent with D24 of section 16; onehome2's use rule D24.3 is reused, not duplicated).**
  `Texture::cls`: kClsCpu (a placed texture the GPU does not write: step A's path), kClsStreamed (a raw view over a page
  the layer wrote last: xmem's new `XL_MEM_PAGE_LAYER_WRITTEN`, set by `xl_mem_wrote` / `xl_mem_pages_wrote*` and cleared
  by a real free AND by a watched CPU write, so a page the title's CPU fills itself, a glyph atlas, loses it; or a WRITTEN
  / PAGES_WRITTEN entry over the record), kClsRaw (the rest). A CPU write: kClsCpu -> kDirty -> the next round, ordered
  by a ticket (X4 as built); kClsStreamed -> kStale with `cpu_stale` (D24.2: its memory has a new owner), not read again
  for a live slot alone, read again when declared again (also when that view came before the worker read the entry) or
  when the layer writes it again (D24.3 as built); a shown one is uploaded once by the valve after 30 frames or 1 s
  (counted, the first 32 said); orphans end (D24.5); kClsRaw -> kStale and read again by the upload worker when used
  (D24.3; unordered, paced, no ticket). Tickets only for what must be ordered: kClsCpu pages are armed with
  `XL_MEM_WATCH_URGENT` (xmem's `kUrgent` in the watch word, cleared when the count goes to 0), the submission compares
  `xl_mem_watch_urgent_hits()`; the upload worker drains the other classes' CPU_DIRTY entries with its journal (<= 4 ms).
  Inside a round: only kClsCpu records, FIFO (oldest dirty first; "large before small" not built). Census counters
  (hits per class, on records uploaded > 120 frames ago, declared again within 60 frames, memory reused within 60
  frames) in the line `d3d12_xs textures X4 classes`. Not built: the exact fault address in the entry (xmem_test checks
  the 64 KiB address; the "fault inside the record's bytes" census needs it). `XL_SYNC_SELECT=shown` restores the
  choice before the audit. `--x4fix classes`: (1) a raw texture the CPU rewrites 20 times (an atlas): every write shown
  within 32 ms, 20 re-reads by the worker, 0 tickets; (2) 200 streamed 4 KiB textures whose 13 pages the CPU rewrites for
  0.5 s (~5,000 submissions): 0 re-uploads meanwhile, 200 made stale, the valve uploads each once afterwards; (3) declared
  again after a CPU write: exact. Control `XL_SYNC_SELECT=shown`: 152,400 re-uploads in the 0.5 s.
- **#8 (major for frame time), the handler's long faults.** (a) `xl_mem_watch_add2` / `_end*` raise the calling thread to
  `THREAD_PRIORITY_HIGHEST` for their slow paths (once per call; counted `priority ceiling raised`). (b)
  `xl_mem_watch_end_some`: a last end takes the view's stripe with TryAcquire and the armer's back-off; if it stays taken
  the page keeps its count (not armed; a read-only view lifts on its next write without an entry) and goes back on the
  graphics module's end list (`ends left for later`). (e) Histograms (log2 us) of t1 (handler entry -> stripe), t2 (the
  lift) and of an armer's exclusive stripe hold, each worst with the paying thread's priority; faults over 1 ms counted,
  and those while a page group or pool is opened as a host heap (`xl_mem_note_busy` around `OpenExistingHeapFromAddress`)
  apart: line `d3d12_xs textures X4 faults`. (c) D30 and (f) are not built; (d) is #6 (streamed records are not armed
  again after a hit).
- **#7** the sync thread drains on its 100 ms tick when no ticket is pending; a shown kClsCpu record it marks (also in
  the drain before (d)) bumps `g_sync_wanted`. Reasoned (an untagged entry at a drain's end); counted `tick drains`.
- **#9** the ticket is decided and stored under `g_ticket_lock` (asked, then seen, both release; readers acquire).
  Reasoned.
- **#10** a record dropped while `kQueued` gets the copy value `kAfterBatch` (deferred and kept tables); the worker's
  flush patches it with its value, the idle worker (nothing recorded) with `g_submitted`; `copy_done(kAfterBatch)` is
  false. The worker flushes when anything was recorded (also a copy into a record that went meanwhile). Reasoned.
- **#11** `texture_placed_take` moves a host texture only when its upload and sync copies are done. Reasoned.
- **#12** a lend marks the record `lent` (counts as shown for the round's choice); a lend of a `kDirty` record pushes it
  and bumps `g_sync_wanted`. `--x4fix lend`: the copy after a CPU write carries the new bytes; old modules: the old ones.
- **#13** the zero tail only for kClsCpu (placed) records. `--x4fix tail`: a raw texture without its last page waits
  (id 0, no zero-tail read), exact when the page is mapped; old modules: uploaded with zeros. Reference hint
  (OpenScarlett: a Bink plane's T# base up to 256 B before the plane): this title's planes are PLACED resources at
  page-aligned addresses (the record's address is the resource's), and the only zero tail is the luma plane's half page,
  which the plane size explains (127.5 pages of 4 KiB tiles, 127 mapped); no raw view of a plane is made. Nothing to
  change; a raw T# 256 B before its bytes would only read 256 B of a neighbour into the first row (not seen).
- **#14** a lapped journal marks only the classes the sync thread takes; the worker's own lap handles the rest (as
  before); a full dirty list is said once.
- **#15** title queues with work in flight that no ticket of a round names are counted (`other title queues busy at a
  round`): not ordered with the copies (deviation 1 above; the console orders nothing there either).
- **#16** placed CPU-filled textures are placed past the limit if they must (never refused: `placed past the limit`),
  go first in the worker's queue and are not paced; one log line per counter report `d3d12_xs textures placed CPU-filled:
  shown / waiting for the first upload (oldest ms) / refused / dirty (oldest ms)`; the sweep's grace is 120 frames or 4 s
  (`XL_TEXTURE_ORPHAN_MS`), whichever is shorter. `--x4fix budget` (limit 0): shown, placed past the limit 1; old
  modules: refused, null. `--x4fix grace`: ended at the write 4.5 s and 0 frames after its last view; control
  `XL_TEXTURE_ORPHAN_MS=600000`: kept.
New switches: `XL_SYNC_SELECT`, `XL_SYNC_POINT_ALL`, `XL_SYNC_WATCHDOG`, `XL_TEXTURE_ORPHAN_MS`; tests only:
`XL_SYNC_TEST_HOLD_MS`, `XL_TEXTURE_TEST_BUSY_MS`, the export `XsTestFramePoint`.
**The game after the fixes** (`ingame.pad`, `--seconds 200`, captures every 2 s, `XL_D3D_STATS=300`, `XL_D3D_DRED=1`,
alone on the GPU, normal priority; `xl-scratch\x4fix\game1.log`, `game2.log`, `cap1`, `cap2`). Both runs lost the device in
the world's loading at frames 1,236 / 1,178 (~50 s; `DXGI_ERROR_DEVICE_REMOVED` found in a fence, DRED: no page fault;
run 2 caused one nvlddmkm 153 at 15:58:29, run 1 none), the same phase as the device-removal branch's runs on main
(frames 1,235 / 1,450 / 2,035): not this branch's. So the prologue (its subtitle) and the menus' body text (the glyph-atlas
question) were NOT reached; the intro video (captures 21-31 s) and the loading art show real pictures, 0 % green. Run 1:
- watch: during the videos (frames 300-900) ~146 hits a frame, all urgent; hits from then to the loss +3,152, of them
  urgent 417: the world's CPU writes over streamed / raw records took no tickets (classes: hits streamed 6,794, raw 458,
  CPU-filled 1,376; streamed made stale 6,600, raw read again 430; valve 2,554 (the first 32 logged: 4 KiB textures of
  formats 71-95, dead textures with stale slots); census: declared again 24, memory reused 1,428: the CPU writes over
  streamed records are reuse, the valve as specified is no falsifier in this title (it also uploads dead textures with
  stale slots; once per 30 frames each)).
- handler: 91,069 watch faults, 245 ms in all, worst 4.4 ms (game2 of C2: 48.6 ms, game1: 477 ms); t1 (entry -> stripe)
  90,809 under 1 us, 1 above 4 ms (priority -2: a below-normal title thread); t2 (lift) mostly 1-4 us, 9 above 512 us,
  worst 3.1 ms; armer's stripe hold worst 571 us at priority 2 (the ceiling); faults over 1 ms: 3, during a group open 0;
  priority ceiling raised 13,140 times; ends left for later 4.
- tickets 457 (0.37 a frame), latency ticket -> signal p50 2.1 ms / p99 10.2 ms (C2: p99 25 ms), points late 0, forced 0,
  left until the worker published them 3, other queues busy at a round 2, tick drains 324 (records marked 12).
- frame times p50 33.35 ms; p99 200 / 56 / 36 / 123 ms per 300 frames; longest 2,944 ms (frames 0-300, pipeline builds).
- video memory at the loss 12,642 of a budget of 14,390 MiB (texture limit 12,854): the world's loading ran into the
  limit (refused 8,540, the section-16 valve dropped 48,225 slot-less records = 15.5 GiB; uploads 1.17 bytes per byte
  streamed): section 16's S6 / D29 work, not X4's; placed CPU-filled records: 58 shown, 0 refused, 12 placed past the limit.

## 16. Textures with one home (design, 2026-11-30, branch `onehome`; S0-S2 built on branch `onehome2`: 16.10)

Problem: while the title loads the world the process holds 14.0-16.3 GiB of video memory (budget 14.0-15.0), nearly
all of it host textures and the blocks they sit in, and 7.1 GiB of page groups are pinned in system memory. D8 and
D13.4 accept that a texture's bytes live twice (the title's pages in RAM, the de-tiled image in VRAM). This section
ends that for streamed textures, and first settles what the measurements show to be the larger faults: host textures
that outlive their bytes, and blocks that are mostly holes. It extends D8, D11, D12 and 14.6 and replaces D13.4
for streamed textures. L3 stays: nothing maps VRAM at a title address; a GPU-homed page has a guard instead of
bytes. X4 (section 15) stays the path for CPU-filled textures and supplies the page chains and the protection.

### 16.1 Measured for this design

Sources: V = `xl-scratch\gates\run-verify.log` (ingame.pad, device lost at ~122 s), L = `xl-scratch\lost\run-fix1.log`
(~220 s), C = `xl-scratch\commit\fix3.log` (~85 s), the code of main f7ac9fd, and `xl-scratch\onehome\rprobe.cpp`
(CPU only, 64 KiB steps; output `rprobe.txt`). No game run was made for this section.

| # | Fact | Consequence |
|---|---|---|
| T1 | V: process video memory 13,980 MiB = GPU blocks 9,616 (151 heaps of 64 MiB) + pool home 2,200 + target tile heaps 1,216 + staging / upload / MSAA 193 + not ours ~755. PLACED in the GPU blocks: 3,632 MiB (20,685 host textures = 3,136). **5,984 MiB, 62 % of the block bytes, are holes** (`vram::in_use()` counts placed bytes, the ledger row heap bytes) | first fit over all blocks, and a block goes back only when empty; the sweep had freed 17.5 GiB at random places |
| T2 | `budget_limit()` = OS budget - (process usage - `vram::in_use()`) - 512 MiB: holes count as foreign memory, so the limit falls by what the sweep frees. V: limit ~6.7 GiB with 7.0 held by the owner: 188,864 host textures refused (83,525 asked again), 156,007 views shown null, ask -> usable 1,277 ms mean, 7.8 s most. L: 78,100 refused | the cap refuses textures while 6 GiB of our own blocks are free |
| T3 | L: host textures 9,546 MiB live in 32,226 (C: 8,904 in 31,945) while the title holds 7,131 MiB of physical pages IN ALL and DirectStorage had written 2,695 MiB (C: 2,624) into page lists. L: 11,478 of them (5.6 GiB) shown by no descriptor | I8 is broken: >= 1.34 x the title's whole page space, ~3.5 x the streamed bytes. Records of earlier owners of the same pages stay (key = address + description + view format; the title rewrites pages in place, old descriptors linger) |
| T4 | V: 64,520 host textures made, 43,829 dropped by the sweep (17,535 MiB); uploads 94,281 = 16,226 MiB, of them 53,674 after journal writes, for 4,604 MiB that DirectStorage wrote into page lists: 3.5 bytes uploaded per byte streamed; most in one frame 245 MiB; 494 GPU waits of title queues. Each of 404,226 journal entries walks every record under `g_lock`: the title's thread in a raw view 238 us mean, 2.0 s most (2.2 us before streaming) | uploads follow writes, not completed textures; the walk is the cost on the title's thread |
| T5 | V: DirectStorage destinations: page lists (`DestinationIsPhysicalPages`: no CPU address) 78,351 requests = 4,604 MiB; CPU_PAGED addresses 82,311 = 6,398 MiB; pools 655 MiB. Journal hits on textures: 53,154 of 53,674 by page number; every census row "in pinned pools 0". 81,931 of 197,826 raw views (41 %) came before their pages were mapped | texture bytes arrive by page list; for 59 % of views the description is not known when the bytes are decoded |
| T6 | V: mean host texture 152 KiB; ~74,000 descriptions, 15.3 GiB: swizzle mode 5 (4 KiB) 13.4 GiB, mode 10 (64 KiB) 1.65 GiB, linear 15 MiB. De-tiling 14.2 GiB/s on one below-normal worker (1.14 s for 16.2 GiB). Decode: zlib 0.62 GiB/s (1.58 ms/MB), BCPack 120 ms/MB, workers' CPU 3.3 ms per MiB out; reads 12 ms mean | the de-tiler (0.07 ms per MiB) is 2 % of the decode cost |
| T7 | Every pool page has title CPU views (the linear map of 99,776 pages at 0xF00000000 plus single maps: 196,480 views = 12,280 MiB over 7,131 MiB of pages); lazy views are off ("views made on touch 0"); M1 covered only the write-combined pool | NO log says whether the title's CPU touches texture pages: census first (S4); the design holds either way |
| T8 | 29 page groups = 7,131 MiB opened as host heaps (each whole, at the first buffer use of one page); the GPU uses 1,930 MiB of them (6,733 regions, mean 287 KiB). Opening: 5,338 ms on the worker and **29 waits of title threads = 5,673 ms** (196 ms each). `OpenExistingHeapFromAddress` takes no size: it pins the whole view | pinning is per view; a hitch per group |
| T9 | The title has heap-indexing root signatures: eviction never ran ("over budget 188,864, all with heap-indexing"); `bound_frame` is per 4,096 entries | no use signal among SHOWN textures |
| T10 | rprobe, page-file section view: `DiscardVirtualMemory` works (1,024 of 1,024; bytes read 0 afterwards, working set -64 MiB per 64 MiB; **469 us per 64 KiB**); `MEM_RESET` 2.1 us (lazy: bytes and working set stay); `VirtualUnlock` trim 7.2 us (bytes kept); decommit refused (158). `SEC_RESERVE` section: +0 commit at creation, 0.62 us per 64 KiB committed, decommit refused (87). Private arena per 64 KiB: commit 0.41, first fill 5.3, decommit 4.0 us. One section per 64 KiB page: create 1.0, map 0.8, unmap + close 9.3 us, commit returns fully | L5 softened: a section page's RAM can be given back (not its commit) |

### 16.2 Decisions

**D24. A host texture exists only for bytes that exist (this is what frees the VRAM; no eviction does).**
1. One host texture per (address, layout): it is made in its family's TYPELESS format, the view's format lives in the
   slot's view description; the record key drops the view format inside a family (sRGB and linear views of the same
   bytes were two host textures; counted `twins_merged`).
2. A write marks `kStale` exactly the records whose bytes it overlaps: DirectStorage's journal entries carry byte
   extents (16.3), the page chains hold each record's byte range per page; MAPPED / ALIASED / CPU_DIRTY name whole
   pages. The record keeps the entry's sequence (`stale_seq`). No walk of all records, no upload at the write.
3. A stale record is read again ONCE: when no DirectStorage request is pending on any of its pages (16.3) and it was
   viewed or copied since the write or still has a live slot. First uploads wait for pending requests the same way.
4. **Supersede.** When an upload of record B completes, every other record A whose bytes intersect B's and that has
   `A.view_seq < A.stale_seq <= B.view_seq` (the stale mark from an entry with exact extents) ends: slots null, host
   texture released (deferred), nothing read back. In words: A's own bytes changed, the title has since declared
   another texture over them and has not declared A again, so no valid program samples A. Records both viewed
   after the write stay (`overlap_live`, counted: sub-views).
5. A record with no live slot, not viewed or copied for `kOrphanFrames`, ends at the first write over its bytes
   (today: after the frames alone, re-uploaded meanwhile). Unwritten, it keeps its texture until D29 needs room.

**I14.** `sum of host texture bytes <= 1.1 x the physical bytes under live records, each byte counted once, + 4 KiB
a record` (+ `overlap_live` bytes). Audited at every counter report; the ratio is printed.

**D25. Blocks without holes; nothing is refused at a cap.**
1. The owner charges HEAP bytes: `outside = process usage - heaps of the owner`; `limit = budget - max(outside,
   1 GiB) - 512 MiB`. A texture is placed whenever `heap bytes + a new block <= limit` or a hole fits it. With I14
   and I7 that always holds (D29.1); `budget_wait` and the retry sweep go.
2. Texture blocks by size class (<= 64 KiB, <= 1 MiB, larger): a freed place is refilled by its own class.
3. Compaction (residency worker): while holes exceed 15 % of the texture blocks, the emptiest block is evacuated:
   VRAM -> VRAM copies on our copy queue (358 GiB/s, F8), at most 16 MiB per present, slots rewritten by `publish`
   after the copy's fence, the old place freed after `frame_retired`, the empty block returned to the host. Pinned
   records (untracked copies) are not moved (counted).
4. Uploads are paced: at most 64 MiB of copies per present (it was 245), records with live slots first.
5. Not chosen: reserved (tiled) host textures over a tile pool as the general form: 28 us + a mapping call (105 us on
   the caller, 0.2-1.3 ms of queue time, F6) against 4.4 us placed (F7), and a 64 KiB floor: the mean texture is
   152 KiB, and the 17,382 small linear textures (23 MiB in all) alone would take 1.1 GiB. Committed: 310 us and
   64 KiB each. Reserved stays for D8.6 and D29.4.

**D26. The home of a streamed texture's bytes is VRAM: the host texture. Its pages then hold no RAM.**
A physical page P becomes **GPU-homed** when all of this holds:
(a) *candidate, by the title's words*: a page of a graphics batch (bandwidth flags 0x280 / 0x380) that DirectStorage
    wrote by page list, `kCpuLatched` clear;
(b) *covered*: every byte of P lies under records that are `kCurrent` (nothing wrote their bytes since their
    upload's read, and X4 watches them since), except at most four 4 KiB blocks, which are copied into the
    **crumb store** (padding and tails between textures: bytes with no description; RAM stays their home);
(c) *quiet*: no hold, no kernel interval (D22), no request pending, no buffer run over it (D30).
The residency worker then, under the page's transition bit: guard up (D27), (b) checked again, crumbs copied, RAM
given back (`DiscardVirtualMemory` through the layer's view, runs of pages in one call, rate-limited), `kGpuHome`.
No assumption about the title's allocator is made: a byte is in a current host texture or in a crumb, or the page
stays. Bytes cross RAM once, in the page's own slot (decode -> RAM -> de-tile -> staging -> texture, as today)
and leave it: RAM is transit, bounded by the upload latency (`ram_transit_bytes`). The page is RAM-homed again by
D27 (a reader), D29.3 (demotion) or its next write.
Not chosen: decoding straight into the host texture (T5: no description yet for 59 %; zlib needs its window in
cached memory; BAR destinations already go through scratch) and a landing buffer of its own (a second owner of
title bytes with extent books in three modules, to save 5-7 us of page faults per page).
Everything else keeps RAM home + image (D8, X4): CPU-filled textures (the video planes are never written by page
list: never candidates), pool textures, mixed pages, pages the CPU touched. `ram_bytes_with_image` (D13.4) is the
duplicate that remains, printed by reason (not candidate / not covered / latched / under a run / not yet dropped).

**D27. The detector is a guard, and the guard is the slow path.** A GPU-homed page's title views are armed with
X4's machinery (15.2: reverse map, `kArming`, stripes, view born under an armed page) in a second mode: no access.
- **Census first (S4)**: the guard goes up at the page-list write instead, RAM kept: a hit is counted (page, read
  or write, the title or which module of ours, seconds since the write), lifted, and latches the page.
- **Materialise**: a hit on a GPU-homed page parks the faulting thread (bounded); the materialise thread reads the
  host textures over the page back on our copy queue (26.5 GiB/s, F8), writes the page through the layer's view
  with the inverse of the de-tiling plan (the plan is a permutation), adds the crumbs, tells xmem
  (`xl_mem_page_settle`): guards down, `kCpuLatched`, waiters go. The records stay current: RAM home + image
  under X4's watch from here on.
- Every other reader takes the same path without a fault: `xl_mem_hold` answers `XL_MEM_AT_GPU`, and the caller
  (a second description over the bytes, a buffer bind or run, a partial DirectStorage write, the frame dump, the
  kernel-read doors) asks for the page first. A whole-page DirectStorage write needs no read back.
- **Latch**: a touched page is RAM-homed until its chain is empty (its bytes have a new owner); a batch whose
  touched share passes 5 % in a minute is latched whole and said in the log. `XL_ONEHOME=0|census|1`.

**D28. De-tiling stays on the CPU, on the upload worker, from the page's RAM into write-combined staging.** Not in
xcrdapi's decode stage (T5; plans and records are the graphics module's). Not a GPU compute pass: it needs the tiled
bytes in VRAM first (a second VRAM copy in transit), pipelines for 15 modes with BCn through integer copies, and GPU
time in the title's frame, to replace 2 % of the decode cost (T6). Revisit only for textures in the VRAM pool.

**D29. Residency: the title's own streaming is the residency manager; ours is a valve.**
1. By I14 and I7 host textures are at most 1.1 x 7.1 = 7.8 GiB (if every title page were texture; 1.9 GiB are
   buffers); with the pool home 2.2 and target tiles 1.2 the owner holds at most 11.2 GiB under a limit of 12.5
   (budget 14.0), by construction. Expected at the scenes measured: ~8 GiB for the process (16.9).
2. `RegisterVideoMemoryBudgetChangeNotificationEvent` wakes the residency worker (no poll per present);
   `SetVideoMemoryReservation` for what the owner holds; `SetResidencyPriority`: pool home and target tiles high,
   texture blocks normal, spare blocks low, so that the host takes ours in our order if it must.
3. When the limit falls below the need: spare blocks and compaction first; then records with NO live slot, oldest
   `view_seq` first, are **demoted**: read back as in D27 into their pages, pages RAM-homed, host texture released;
   viewed again they upload as D8. Restore is never from the pack (12 ms read + 1.6-120 ms/MB decode, and file
   identities to keep) and there is no compressed cache: RAM is the large side here (62 GiB against 14).
4. Shown textures have no use signal (T9) and are never dropped (a null view is a wrong picture). Last valve, built
   last: the largest shown textures lose mip 0: a host texture of mips 1..n replaces it (VRAM -> VRAM), slots
   rewritten, mip 0 demoted to RAM, restored when the budget returns (`mip_trimmed`). After that: `vram.SPILL`.
5. `Evict` / `MakeResident` are not used: they act on heaps, a placed texture shares its heap, use of an evicted
   heap is an error, and T9 says no block is known to be unused.

**D30. A page group is not pinned whole: a buffer run is pinned alone.** The group keeps its section and its
storage by page number (zero copies, no moves), made `SEC_RESERVE` and committed as pages are first used (T10). The
layer's whole view is never opened as a heap. For a region (14.6: a run of pages the GPU reads as one buffer) xmem
maps a second view of exactly that run; the graphics module opens heap and buffer over THAT view. Pinned: the runs
(~1.9 GiB, T8) instead of 7.1 GiB; an open is ~0.1-0.3 ms on the worker (190-1,000 us/MiB) instead of 126-278 ms.
A region that grows is built again and the old one retired by frame. Needs probe P1 (16.7 S3); the fallback is
`XL_PAGED_PIN=group`, under which D26 gives no RAM back inside a pinned group (a heap locks its pages).
Not chosen: smaller groups (texture and buffer pages interleave page by page, T8: any fixed size pins the mix);
mirror tiles for buffers (D7: +1.9 GiB of VRAM for bytes RAM holds; revisit only if geometry read across PCIe at
13-21 GiB/s instead of 860 (M7) shows in GPU time once the world draws).

**I15.** Every byte of a GPU-homed page is under a current record or in a crumb; the page has no hold, no
unguarded title view and no run heap. **I16.** Every byte under a current record has a home: its page is
RAM-homed, or the record's texture is complete. **I17.** The only wait of a title thread added here is a guard
hit, counted with its time.

### 16.3 Data structures

xmem (per physical page, committed with the page books; 2 bytes a page more, 0.5 MiB per 16 GiB of page space):

| | Content |
|---|---|
| meta bits `kCandidate`, `kGpuHome`, `kCpuLatched` | (a) of D26; "no RAM bytes"; "touched by a CPU while guarded". Changed only under the page's `kMoving` bit (the transition lock that exists) |
| `pending[page]` (16 bits) | DirectStorage requests submitted and not done. xcrdapi reads a request's page list at `Submit` (once, as today at start) and counts there |
| watch word, slot bit `kGuard` | X4's (15.2) with the mode "no access"; a view born under a guarded page is born guarded |
| materialise ring (256 entries) + event | pages whose bytes are wanted, with the waiting thread's wake address |

```
XL_MEM_API void   xl_mem_pages_wrote2(const uintptr_t* numbers, size_t count, uint32_t first_offset, size_t bytes);
XL_MEM_API void   xl_mem_pages_pending(const uintptr_t* numbers, size_t count, int delta);   // xcrdapi: Submit, done
XL_MEM_API bool   xl_mem_page_state(uint32_t page, uint32_t* flags, uint16_t* pending);
XL_MEM_API bool   xl_mem_page_guard(uint32_t page);                         // kMoving taken, (c) checked, guard up
XL_MEM_API void   xl_mem_page_drop(uint32_t page, bool go);                 // go: discard, kGpuHome; else guard
                                                                            // down; kMoving released either way
XL_MEM_API size_t xl_mem_page_wanted(uint32_t* pages, size_t max, uint32_t wait_ms);   // the materialise thread's
XL_MEM_API void*  xl_mem_page_fill(uint32_t page);                          // the layer's pointer to write it back
XL_MEM_API void   xl_mem_page_settle(const uint32_t* pages, size_t count);  // bytes are back: RAM-homed, waiters go
XL_MEM_API void*  xl_mem_run_view(uint32_t home, uint64_t offset, uint64_t bytes);     // D30; ..._run_unview
// xl_mem_hold / xl_mem_page_hold on a GPU-homed page: false with info.state = XL_MEM_AT_GPU. A writer of the
// WHOLE page passes XL_MEM_HOLD_OVERWRITE and gets the slot: RAM-homed again (in transit), the guard stays up.
```
Ledger rows: `pages.gpu_home`, `pages.guarded`, `pages.transit`; audit: I15 by walking the pages against the views.

d3d12_xs:
- **Page chains** as 15.2 (C1), each node with the byte range its record covers in that page. `covered(P)` =
  union over the chain's current records, computed when a record becomes current, never per frame. **Crumbs**:
  pooled 4 KiB blocks {page, block, bytes}, at most 4 a page, row `texture.crumbs`.
- **Record**: `view_seq`, `stale_seq`, `upload_seq` (journal sequences), state `kStale`, flag `kVramHome` (a
  page of it was dropped), the plan's inverse on demand; `budget_wait` goes.
- **Blocks**: class and fill per block, the compaction cursor, `vram.block.holes` row; `outside` from heap bytes.
- **Run heaps** (`xs_paged.cpp`): per region its own view, heap and buffer; rows `paged.run_heaps` (bytes pinned).
- Threads: the upload worker (as today), the sync thread (X4), the **materialise thread** (normal priority; owns
  a list, an allocator and a 32 MiB readback block), the **residency worker** (below normal: drops, compaction,
  demotion, block returns; woken by the budget event, a present, or pressure).

### 16.4 Lock order and threads

xmem: `kMoving` of a page -> `kArming` -> stripe of a view -> rev lock (15.3 with one level in front).
`xl_mem_page_guard` takes `kMoving`, checks (c) and arms; `xl_mem_page_drop` discards and sets `kGpuHome`, or
disarms. Between the two the graphics module takes `g_lock` once ((b), <= 16 KiB of crumbs): the one place where
`kMoving` is held over a module lock; nothing takes them the other way round. A hold that finds `kMoving` waits
as for a move today. The fault handler takes one stripe shared, sees `kGuard`, puts the page in the ring, lets
the stripe go, THEN waits on the page's wake address holding nothing (bounded 2 s; after that it lifts the guard,
the title reads zeros, `materialise_timeout` is counted and said).
d3d12_xs: `g_drop_lock` -> `g_lock` -> vram lock (leaf) as today. Chains, states and masks under `g_lock`. No lock
of the module is held across an xmem call, a host call or a wait. The materialise thread never waits for a title
thread, a title queue or the upload worker's batch: it submits to the copy queue under `g_copy_lock` (leaf) and
waits for its own fence value. A parked title thread may hold title locks: nothing of ours needs them.
Per bind and per draw: nothing new (a moved or demoted texture is a slot rewrite by `slot_write`, which a title
write always wins). The submission path keeps its two loads (15.4).

### 16.5 Sequences

**Load.** (1) `Submit`: xcrdapi counts `pending` on the request's pages. (2) Decode into the pages' slots through
the window (a whole-page write of a GPU-homed page takes the slot without a read back; a partial one asks for
the page first); `xl_mem_pages_wrote2`, `pending` down. (3) Upload worker: entry -> the records it overlaps `kStale`.
(4) A record with a view or a live slot and `pending == 0` on all its pages: epoch, hold, de-tile into staging,
copy, `kCurrent`, `upload_seq`; D24.4 on its pages' chains; pages that (b) now holds for go on the drop list.
(5) Residency worker, per run of pages: `xl_mem_page_guard`; (b) again under `g_lock`; crumbs; `xl_mem_page_drop`.
**Bind / draw.** Unchanged. A view of a record whose pages are GPU-homed finds the record current: one hash probe,
no memory touched. A view with ANOTHER layout over such pages asks for the pages (D27), then uploads from RAM.
**CPU touch.** Fault -> ring -> materialise thread: under `g_lock` collect the chain's current records; read back
the subresources that cover the page; inverse plan and crumbs into `xl_mem_page_fill`; `xl_mem_page_settle`; X4
arms the records' pages as for any CPU-filled texture. The title's thread waited ~0.1-1 ms (61-654 us per copy, F8).
**Evict (valve).** Budget event -> residency worker: spare blocks, compaction, then slot-less records by
`view_seq`: read back -> fill -> settle -> host texture to the deferred list. No slot changes (there is none).
**Restore.** The record is viewed again: D8's upload from its RAM-homed pages; later D26 may drop the pages again.
**Supersede / free.** A write: the records under it `kStale`; an orphan ends at once; B's upload ends A (D24.4): no
read back in either case, so a recycled page costs one upload and no copy out.

### 16.6 Failure modes

| Failure | Prevented by |
|---|---|
| A valid texture is ended by D24.4 | only if ITS bytes were written (exact extents: a neighbour in a shared page does not count) AND another layout was declared over them since AND it was not declared again; `XL_TEXTURE_SUPERSEDE=0`; the count of records ended with a live slot is printed (those are stale descriptors: sample 32 of them in the log with both descriptions) |
| A page is dropped while someone can still read it | (c) under `kMoving`; I15 audit; every reader of ours goes through holds (`XL_MEM_AT_GPU`); the title's CPU through the guard; GPU buffer reads through D30's run (a run over a GPU-homed page asks for it first) |
| Kernel reads or writes a guarded title view (W4: the call fails, no fault) | `NtReadFile*` doors of x4b ask for the pages first; `NtWriteFile` gets the same door. Other system calls with a buffer in a guarded page fail for the title: not seen by any census (residual risk; the pages are texture bytes the title never addressed); `XL_ONEHOME=census` cannot show it, a failing call's status can: log `STATUS_ACCESS_VIOLATION` returns of the doors |
| Mixed page (texture + bytes of something not viewed) | more than four uncovered 4 KiB blocks: never dropped; up to four: kept in crumbs, byte-exact at the return (both are tests of S5) |
| A CPU write lands while the page is being dropped | guard up FIRST, then (b) again (a write before the guard made its record stale through X4: the drop is called off), then crumbs, then discard |
| Read back differs from what was written | BCn and uncompressed formats are copied bit-exact both ways; proven per plan (S5: tile(detile(x)) == x over the 3,380 descriptions); a record uploaded from fewer bytes than its layout (the Y plane's missing page, x4a) is never `kVramHome` |
| Write during the upload read | X4's rule: epoch, then read; an entry >= `upload_seq` leaves the record stale: not covered, not dropped |
| Materialise blocks (copy queue stuck, device lost) | bounded wait, then zeros + count + log; the upload path's pause (finding 14) applies to it |
| Fault storm (the title scans its pool) | latch per page and per batch (D27); a latched batch is never guarded again in this run |
| Discard costs too much CPU (469 us per 64 KiB) | one call per run of pages, rate limit, `ram_drop_pending` counted; falsifier in 16.8 |
| Compaction or demotion moves a texture a list samples | the source stays until `frame_retired` after the slot rewrite; our copy queue only reads it; untracked copies (pinned) are never moved |
| Run heap over pages that are remapped | as regions today: the mapping event shrinks the region; its view and heap go by frame, never by a queue drain |
| Device loss in the new GPU paths | xstest and xmem_vram_test with DRED before any game run; alone on the GPU; one switch per mechanism (`XL_VRAM_COMPACT`, `XL_TEXTURE_SUPERSEDE`, `XL_PAGED_PIN`, `XL_ONEHOME`) |

### 16.7 Implementation steps, in order, with tests

S1-S2 give the VRAM result (S2 needs write extents and `pending` from xmem and xcrdapi: small); S3 is
independent; S4-S5 need x4b (B1-B3) merged and its open GPU hang found. Fresh Fable audits after S2 (states,
slots, supersede) and after S5 (guard, drop, materialise).
- **S0 counters (d3d12_xs).** `vram.block.holes`, the I14 ratio, `twins`, uploads per page-list byte, write ->
  current latency; with S2's chains: the share of pages under records for which (b) holds (S5's worth).
- **S1 blocks (D25).** `xstest --blocks`: 3,000 textures in the game's size mix, a random two thirds dropped:
  heap bytes <= 1.15 x placed within 300 frames, every survivor texel-exact, a tracked copy shows the moved
  texture; 0 refusals while placed < limit. Controls that must FAIL: `XL_VRAM_COMPACT=0` (holes > 40 %); the old
  limit formula (>= 1 refusal). Game: `budget refused` 0, holes <= 15 %.
- **S2 lifetime (D24; includes X4 C1's chains).** `xstest --supersede`: A viewed and uploaded at X, its pages
  written by number, B of another layout viewed there: A ended, its slot null, VRAM = B. Negative controls: a twin
  format view (one host texture, both slots exact); A viewed again after the write (uploaded, not ended); a
  sub-view without a write (both live); a write to OTHER bytes of a page A shares (A neither uploaded nor ended);
  `XL_TEXTURE_SUPERSEDE=0` must fail the VRAM check. Once-upload: a texture written by 8 requests of one
  submission is uploaded once (control without `pending`: more). 10,000 cycles: rows at the baseline, audits 0.
- **S3 runs (D30).** P1 first (`gpumem_probe run`): a heap over a second, smaller view of a section whose whole
  view stays unpinned; `QueryWorkingSetEx`: pages outside the run not locked; 8,192 such heaps alive; open and
  close times. Then `xmem_vram_test` pattern (d) and the remap rounds through run heaps; control
  `XL_PAGED_PIN=group`: the untouched page IS locked.
- **S4 guard and census (xmem, then one game run).** `xmem_test test guard*`: read and write fault once, one
  census entry each; a view born under a guarded page; `ReadFile` through the door; never-guarded pages never
  fault; after settle none. Game (`XL_ONEHOME=census`): the numbers of 16.8.
- **S5 GPU home (D26, D27).** `detile_test inverse`. `xstest --onehome`: pages written by number, viewed, uploaded:
  the pages are not resident (`QueryWorkingSetEx`), `pages.gpu_home` up, texels exact; a CPU read through the
  title's view returns the original bytes (1 materialise); a second layout, a buffer bind, a partial write: each
  1 materialise; a whole-page write: 0; a page with a 4 KiB uncovered tail is dropped and the tail returns
  exact. Negative controls: a half-uncovered page and a page written by the CPU after its upload are never
  dropped; `XL_ONEHOME=0`: pages resident (the "not resident" check must fail). Stress: 4 threads, 10,000 cycles
  of write / view / drop / touch / overwrite / release; audits 0, rows at the baseline.
- **S6 valve (D29).** `XL_VRAM_LIMIT_MB` below the need: slot-less records demoted, restored exact, never a null
  view in a live slot (control: main shows null views); budget event, reservation, priorities; mip trim last.

### 16.8 Measurement plan (a bold condition falsifies a decision)

Game: `xlaunch` with ingame.pad to the 120 s point, `XL_D3D_STATS=300`, A/B per switch, never under `--debug`.
- I14 ratio (expect <= 1.1; L was >= 1.34): **> 1.2 after S2: a reuse pattern escapes D24.4; dump the worst chains.**
- Holes / heap bytes of texture blocks, p95 (expect <= 15 %; V was 62 %): **> 25 %: size classes do not hold;
  textures >= 1 MiB go to a tile pool.** Compaction MiB per present and its copy-queue time.
- Process video memory at 120 s (V 13,980 MiB): expect <= 9,000; refused 0; null views in live slots after the
  first upload 0; SPILL 0. Uploaded MiB per page-list MiB (V 3.5): expect <= 1.2.
- Title's thread per raw view (V 238 us mean, 2.0 s most): expect ~2 us, most < 1 ms. Write -> current p50 / p99
  (expect < 50 / < 300 ms); `ram_transit_bytes` p99 **> 1 GiB: uploads starve; pacing or priority is wrong.**
- Census: guard hits by the title on candidate pages per minute, by batch and by seconds since the write:
  **more than 1 % of the candidate pages a minute, or any steady rate: that batch stays RAM-homed (S5 off for
  it).** Hits by our own modules: 0, else fix the reader.
- Share of candidate pages under records for which (b) holds, and crumb bytes per dropped page: **< 50 % of the
  pages: S5 is not worth its risk; stop after S4** (the VRAM result does not depend on it).
- S5: materialise events per minute in the world (expect 0; **> 10: the latch or (a) is wrong**), title-thread
  wait p99 (< 2 ms), drop CPU (**> 5 % of one core averaged: use `MEM_RESET` + trim after a probe of its effect,
  or leave the pages resident and count them**), `ram_bytes_with_image` by reason.
- S3: run heaps alive, open p50 / p99 (**p99 > 2 ms, > 20,000 alive, or any device loss in the harness: back to
  group pinning**), title-thread waits for opens (V 5,673 ms: expect < 50 ms in all), pinned MiB.
- Frame times p50 / p99 / max and the render thread in our functions per frame: unchanged within 5 %; no present
  to present > 50 ms that the new workers' tick counters explain. Ledger rows, both audits, commit, nvlddmkm events.

### 16.9 Expected savings (estimates from 16.1; the counters of S0 replace them)

| | today (V / L) | after S1-S2 | after S3-S5 |
|---|---:|---:|---:|
| host textures | 3.1 GiB in 9.6 of blocks / 9.5 in 12.0 | <= 1.1 x live streamed texture bytes: ~3 GiB in ~3.5 of blocks | same |
| process video memory | 14.0 / 16.3 GiB | ~8 GiB (bounded 12.1 by I14) | same |
| process commit from graphics heaps (L6) | 12.9-13.6 GiB | ~7.5 GiB | same |
| pinned system memory (page groups) | 7.1 GiB | 7.1 | ~1.9 GiB (runs) |
| RAM under streamed textures | all of it twice (~3 GiB) | twice | once, in VRAM: ~3 GiB x the covered share given back; the 0.7 GiB under GPU-written targets (14.7.1) is never committed |
| upload traffic per 120 s | 16.2 GiB | <= 5.5 GiB | same |
| title-thread waits | 5.7 s for group opens, views up to 2 s | views ~2 us | opens < 50 ms |

### 16.10 Steps S0-S2 as built (branch `onehome2`, 2026-11-30)

**S0, the counters** (`xs_texture.cpp` `onehome_stats` / `texture_onehome_line`): one line `d3d12_xs onehome:` at every
counter report and with the 30-second commit line (`xs_census.cpp`): process video memory against the OS budget and the
texture limit, the owner's heap bytes, texture blocks / placed / holes (dedicated apart), host textures against the
physical bytes under live records (the I14 ratio: the union of the chains' byte ranges per page + the console size of
records without page nodes + 4 KiB a record), refused, valve, upload bytes per streamed byte (page lists by their exact
extents + writes by address), write -> current p50 / p99 (journal entry seen -> upload complete, shown records), stale
marks, ends at a write, supersedes (with a live slot), overlap_live, twins, parked / pending timeouts, paced, compaction
(moves, MiB, ms, blocks), pages under records and the (b)-covered share with crumbs per page. Counters for the tests:
`XsTestCounter` (`texture_superseded`, `texture_twins`, `vram_texture_block_bytes`, ...).

**S1, blocks (D25)**: `vram::place_texture` (`xs_vram.cpp`): host textures by size class (<= 64 KiB, <= 1 MiB, larger) in
blocks of their own class, **8 / 16 / 32 MiB** (not one 64 MiB class: with 64 MiB blocks `xstest --blocks` ended at
1.21 x, the last block of each class is the slack), best fit by block, never in the block being evacuated. A new block
only while `heap_bytes() + block <= limit`, a smaller one (4 MiB steps) when less room is left: nothing is refused while
the budget has room. The limit (`budget_limit`): `budget - max(usage - heap_bytes, 1 GiB) - 512 MiB`; past it the valve
(D29.3 in its S1/S2 form: slot-less records, oldest `view_seq` first, no read back since every page is still RAM-homed)
and a refusal (counted; `budget_wait` and its retry stay for that case, contrary to D25.1's "they go": a real cap is
still possible before S6). Compaction (`compact_step`, on the upload worker between batches, not a residency thread of
its own): the emptiest texture block whose records fit into the holes of FULLER blocks of its class is evacuated (moves
only from emptier to fuller blocks: the first version, which allowed any block, moved 1.0-1.3 GiB for 0.22 GiB of
textures back and forth), VRAM -> VRAM `CopyResource` on our copy queue with the value the step predicts, slots
rewritten after the fence, the old place deferred by frame and copy fence; pinned records and records the sync thread
or the worker own are not moved (`Texture::moving` keeps the sync round off them). Threshold **12 %** of the texture
blocks (D25.3 said 15 %, which allows 1.18 x; 16.7's check is 1.15 x); budgets per present: uploads 64 MiB
(`XL_TEXTURE_PACE_MB`), compaction 16 MiB (`XL_VRAM_COMPACT_MB`), per 33 ms without presents; shown records first.
The "last block of its class" kept as the spare is now per class AND kind (texture blocks made the general class's last
block go back: xmem_vram_test made three 64 MiB blocks again each round).

**S2, lifetime (D24)**: `xmem`: `xl_mem_pages_wrote2` (journal PAGES_WRITTEN entries carry their run's byte extent in
`address`), `xl_mem_pages_pending` / `xl_mem_page_state` (2 bytes a page); `xcrdapi`: pending +1 at Submit for page-list
destinations, -1 at done (after the entry), `wrote2` with `DestinationPageOffset`. `d3d12_xs`: one host texture per
(address, layout) in the TYPELESS format of the view's family (raw views; placed CPU textures keep the typed format:
their texture may move to the resource, whose own views may name no format; a typeless one there removed the device in
`xstest --cpu-texture`), twins counted. Page chains for EVERY read of physical pages (armed only under X4's watch), each
node with the record's byte range in the page; an address index (64 KiB buckets) for entries by address. A write marks
`kStale` only the records whose bytes it overlaps (`mark_written`), with `stale_seq` / `exact_seq`; a stale record is read
again once when shown or viewed / copied again (D24.3) and after no DirectStorage request is pending on its pages (the
worker parks it; bounded 2 s); a slot-less record not viewed for `kOrphanFrames` ends at the write (D24.5) and is no
longer dropped for the frames alone. Supersede (D24.4) when B's upload completes, AND from A's side when the write's
entry is read after B's upload already read the new bytes (`superseded_now`: B current with `read_epoch > A.exact_seq`;
the worker reads the journal between batches, so B viewed right after the write is often uploaded first). Switches:
`XL_TEXTURE_SUPERSEDE`, `XL_TEXTURE_PENDING`, `XL_TEXTURE_PACE_MB`, `XL_VRAM_COMPACT` (`hold`: paused, for the test),
`XL_VRAM_COMPACT_MB`, `XL_TEXTURE_LIMIT_OLD`; tests `XL_VRAM_TEST_BUDGET_MB` / `XL_VRAM_TEST_OUTSIDE_MB`.

**The X4 watch's re-uploads** (the 10 GiB of unused textures in the world's loading): D24.3 is the rule by use. Before,
a write re-uploaded every record with a slot in its LIST (also slots the title had written over long ago) or viewed in
the last 120 frames; now only shown records (a live slot) or records viewed or copied since. CPU_DIRTY records were
already chosen by `shown_now` in the sync round; they are unchanged.

**Tests** (all in build.cmd): `xstest --blocks` (3,000 textures, 4 KiB .. 2 MiB, mean ~210 KiB; two thirds dropped:
holes 70.5 %; 300 more with 32 MiB of room for new heap: made 300, refused 0; compaction to 1.056 x (holes 5.3 %), 529
moves = 78.5 MiB; 1,288 survivors and 64 tracked descriptor copies exact; audit 0) with its controls
`XL_VRAM_COMPACT=0` (2.66 x, 62 % holes) and `XL_TEXTURE_LIMIT_OLD=1` (95 of 300 refused); `xstest --supersede` (A ended,
its slot null, live bytes = B's; twins: one host texture, UNORM and UINT exact; A viewed again after the write: not
ended; a sub-view without a write: both live; a write to other bytes of a shared page: 0 uploads, to its own bytes: 1;
8 requests of one submission: 1 upload; 10,000 cycles in ~0.6 s: <= 2 records, audit 0) with its controls
`XL_TEXTURE_SUPERSEDE=0` (A stays: 3 checks fail) and `XL_TEXTURE_PENDING=0` (8 uploads). Changed with the semantics:
`xstest --lost` check 4 (kept while unwritten, ended at the write over its bytes) and 5 (20 x 4 MiB under 64 MiB: the
owner's heaps <= 64 MiB, refusals >= 1), `--cpu-watch` check 4 (the pages are written to end the records),
`xmem_vram_test` (the spare row's growth left out of the commit check).

**The game** (`ingame.pad`, `--seconds 300`, `XL_CAPTURE` every 5 s, `XL_D3D_STATS=300`, alone on the GPU; logs and
captures in `xl-scratch\onehome2`). Run 1 (game1.log) found a placement fault: best fit tried only the 8 fullest blocks
of a class, the most cut up ones, then made a new block: holes 60 % (7.9 GiB of texture blocks for 3.1 GiB placed), the
heaps at the limit, 144,127 textures refused, the valve dropping 8.5 GiB; the device was removed at ~90 s
(0x887a0005, no driver event). Fixed (every block of the class is tried, fullest first). Run 2 (game.log), the numbers
of 16.8 at ~65 s, when the world was loading (16.1's V was at 120 s):

| | before (16.1 V / T1-T4) | after (run 2, ~65 s) |
|---|---:|---:|
| process video memory / budget | 13,980 / 14,000 MiB | 9,242 / 15,209 MiB |
| texture blocks / placed / holes | 9,616 / 3,632 MiB / 62 % | 5,184 / 5,079 MiB / 2.0 % (+ 51 MiB dedicated) |
| host textures refused | 188,864 | 0 (valve 0) |
| uploaded per streamed byte | 3.5 (16.2 GiB for 4.6) | 0.50 (1,486 MiB for 2,991 MiB: page lists 239, by address 2,752) |
| most upload bytes in one frame | 245 MiB | 64.3 MiB (paced) |
| title's thread per raw view | 238 us mean, 2.0 s most | 2.1 us mean, 6.9 ms most (43,124 views) |
| I14 ratio | >= 1.34 (L) | 1.21 (31,317 textures = 5,126 MiB over 393 MiB by page + 3,721 MiB of records without page nodes, not de-duplicated) |
| write -> current p50 / p99 | - | 24.8 / 1,567 ms |
| supersede / with a live slot / overlap live | - | 197 (51 MiB) / 59 / 147,287 |
| (b)-covered pages (S5's worth) | - | 61 % of 6,888 pages under records |
| process commit (graphics heaps) | 12.9-13.6 GiB heaps (L6) | 16.67 GiB at 60 s (our heaps 10.34, compiler 2.57) |
| frames p50 / p99 (30-60 s) | - | 33.4 / 93.2 ms |

At ~65 s the copy queue of ours stopped at fence 330 (`our copy queue did not reach 331 within 2 s`, repeated): frames
stopped, no device removal and no nvlddmkm event until the end at 300 s; compaction had made 3 moves by then, the
uploads were as before: by all signs the GPU stalled in the world's loading (the address-0 fault another agent works
on), not a hang of the texture path; not reproduced again (two game runs in all, 0 nvlddmkm 153 events from them).
Captures up to 50 s: the intro video (30 s) shows a real picture, the loading art (40 s, 50 s) is right; the
prologue's subtitles were not reached in either run (the coordinator's question about the garbled second subtitle stays open: the user's
run3 log of main shows 87,307 textures refused for the budget and only 13,960 asked again, which S1 removes).

**Open for S3-S5 and after**: (1) the world's loading stall (our copy queue at 330, frames stopped) must be found before
the 120 s point of 16.8 can be measured; (2) compaction churn is bounded (moves only into fuller blocks: 520 moves for
1,288 textures in the test); its copy-queue time in the world is not measured yet; (3) I14 counts records without page
nodes (CPU_PAGED textures read by address: 3.7 GiB in run 2) by their console size without de-duplication: byte ranges by
address would make the ratio exact (it read 1.21, over 16.8's 1.2, partly for that reason); (4) the valve has no read
back (right while every page is RAM-homed; S6 adds it with D27's read path); (5) pending counts only page-list
destinations: DirectStorage writes by ADDRESS (2.75 of the 2.99 GiB streamed in run 2) are not waited for, so a shown
texture written by several such requests may be read more than once; (6) placed CPU-filled textures keep typed host
textures (no twin merging for them); (7) supersede ended 59 records that still had a live slot in run 2: look at the 32
logged pairs before S5 relies on it; (8) the "16.8 at 120 s" figures, frame times in the world and the prologue's
subtitles need a run past the stall; (9) S3 (runs instead of whole groups), S4 / S5 as designed: the (b)-covered share
was 61 % of the pages under records (> 50 %: S5 is worth its risk by 16.8's rule).

### 16.11 Run-heap probe and fallback (S3, branch `onehome3`)

P1 used section subviews with 8,192 live 64 KiB D3D12 heaps and placed buffers (512 MiB of extents).
Aliasing was byte-exact, the untouched page reported `Locked=0`, and the device stayed healthy.
Open p50/p99 at Idle were 1,278.5/59,445.8 us, close p50/p99 17,385.2/381,631.2 us.
The 256 MiB whole-view control opened in 232.0 ms and also reported `Locked=0`, so this
driver's working-set bit did not distinguish the two forms of pinning. The first probe
attempt needed the same ALLOW_CROSS_ADAPTER buffer flag used by the graphics module.

The 2 ms p99 cutoff in 16.8 selected whole-group pinning. The run-heap experiment commits
slots when xmem issues their page numbers, maps a second
view over the run and opens it on the page worker. Aliases of an identical extent share a
buffer. A remap invalidates the changed tail or replaces the region when it grows. The old
section view remains until its last region hold and GPU retirement. The `paged.run_heaps`
row counts the view bytes and `paged runs` logs opens, closes, delayed unmaps and wait times.
The opt-in `xmem_vram_test` run completed 214,554 remaps and 3,000 dispatches across its
four churn rounds. It recorded zero incorrect words after remapping, 2,003 opens and closes,
zero audit mismatches, and 934 title-thread waits totalling 9,533 ms.

A later run passed the 16 MiB pin check and the first remap round, then hit DEVICE_HUNG
during dispatch at frame 1,524. DRED stopped at the pattern dispatch, and the System log
recorded two event 153s. Address-only root views have no extent. A bind can obtain a
short run during a concurrent remap while its shader still reads the full buffer. That
is an unsafe path even without a DRED allocation. The runtime now uses the whole-group
fallback even if `XL_PAGED_PIN=run` is requested. The host-only P1 probe remains available.

### 16.12 Slot-less residency valve (S6, branch `onehome3`)

The upload worker responds to DXGI budget notifications and failed placements. It returns
empty texture blocks, tries compaction, then selects slot-less records in last-view order.
A bounded readback batch runs on the existing copy queue. The worker rechecks the record and
its slots after the copy, and the existing deferred release keeps the old placement through
frame retirement. Placements awaiting reclamation are retried by their actual host size.
DXGI reservation updates follow changes in owned memory. Pool and target heaps use high
residency priority, active texture blocks normal and spare texture blocks low.

S5 is pending, so title RAM still holds the authoritative pages. Readback uses a reusable
staging buffer and D8 rebuilds the image from those pages. Keeping one RAM copy also preserves
newer title writes made during readback. A record that already has a live descriptor is
kept throughout the pressure pass. Restored descriptors use the existing asynchronous
publication path. Mip trimming and the S5 materialisation path remain open.
The orphan sweep keeps demoted record identities while they occupy at most one quarter
of the record table. It can age out older demoted records above that threshold.

`xstest --valve` uses `XL_VRAM_LIMIT_MB=32` and samples survivors, incoming textures and
restored textures. `XL_TEXTURE_VALVE=legacy` exercises the original immediate-refusal
path as a control.

At Idle on the RTX 5080, the 32 MiB test passed 17 checks. It read back six 4 MiB textures,
restored two, deferred six placement attempts, and refused zero. It recorded one DXGI budget
event and one successful reservation. The legacy control failed eight checks with five
refusals and zero restores. The all-shown pressure case in `xstest --lost` made ten and
refused ten of 20 valid textures under its 64 MiB cap.

### 16.13 World-load measurement (branch `onehome3`)

One `ingame.pad` run requested 150 s with capture, overlay and DRED. It rendered the intro
and loading art, then lost the device at frame 1,353. The final counters show 13,250 of
14,390 MiB of process-local VRAM, zero observed spills, 8,724 demotions (566 MiB of
placements), six restores, zero refusals and 95,497 deferred placement attempts. The
last 153 present intervals had p50/p99 of 33.35/46.25 ms. Page-group and range heaps
pinned 7,039 MiB and their opens cost title threads 6.13 s. The last process commit
sample was 20.13 GiB. See `xl-scratch\codex\onehome3\REPORT.md` for the timeline.

DRED stopped at a one-group dispatch of `4bea255d6efa3fb8`, also identified in branch
`fault`. No DRED page fault was recorded. Three nvlddmkm 153 events occurred during the
game, and two occurred during the earlier run-heap stress test. The group fallback and
the final 32 MiB valve harness passed before the game, with no new driver resets.

## 17. Raw addresses in translated shaders

A GLOBAL instruction supplies a byte address. With the null scalar operand the vector pair contains the
address. With a scalar pair, add the lane's unsigned 32-bit offset to that pair. Add the signed 12-bit
instruction displacement before testing the address. Carry across bit 32 participates in both additions.
The local SDK graphics memory overview describes the shared address space. Its standalone traversal headers
use the global-load intrinsics for nodes. The GPU addresses of D3D12 resources on this PC are assigned by
the host. A shader must translate before dereferencing one.

### Pool fast path and physical directory

The private descriptor table in space 96 costs one root DWORD. Its first three descriptors expose a raw UAV over
one writable physical buffer, a byte-addressed directory SRV, and a CBV containing the fast range's 64-bit base
and byte count. The remaining UAV descriptors name up to 4,096 physical buffers. Existing title descriptors keep
their indices. A recording allocator retains every descriptor heap it used until successful reset or destruction.

The fast range is the largest writable contiguous title range starting at offset zero in its physical buffer.
The shader first checks the complete access against that range. On a miss it searches the sorted directory by
64-bit title address. Each 24-byte row contains the title base, length, physical descriptor index, write permission
and byte offset. Adjacent rows coalesce only when virtual addresses, physical offsets, permissions and the buffer
all agree. Across a 64 KiB mapping boundary the shader resolves both fragments before issuing either write.
A missing or misaligned load produces zero in every destination. Loads can read a read-only row. A missing,
misaligned or write-protected store drops all its bytes.
Loads support byte, halfword and one to four dwords. Stores support one to four dwords. Aligned integer GLOBAL add and subtract
use host InterlockedAdd and return the prior word when GLC is set. Floating maximum follows the RDNA2 ISA
ordered greater-than rule. A compare-exchange loop compares float encodings as unsigned keys, preserving
subnormals, NaN payloads and the stored sign of an equal zero. A failed exchange supplies the next observed
word. When that observation already wins, the operation can finish immediately. The scalar raw-load path checks up to 16 dwords as one span and
captures the base and offset before writing possibly overlapping scalar destinations.

The directory points into the existing WC/BAR and pinned RAM pools, page-group and range-home buffers. For a
physical page in an ordinary 2 MiB chunk, it opens a separate view of the same section with
`OpenExistingHeapFromAddress`. The view, heap and UAV buffer retire together. No title bytes are copied.
GPU-only aliases carry their source mapping's read and write permissions through alias chains. The reservation
keeps its original allocation attributes for other xmem consumers.

At first use the CPU reads xmem allocation and page metadata. Subsequent map, unmap and range notifications
coalesce into dirty address intervals. The queue resolves the current intervals immediately before executing a
list that uses the table. It publishes a new directory generation only when mappings changed or the directory
was released. All reader queues signal their own progress fences after execution. Before replacing a generation
or modifying descriptors seen by earlier submissions, the CPU retires those readers with bounded waits.
A closed list submitted again therefore sees current page mappings. The exit counters include binding and hold
counts, publications, metadata bytes, pages revisited, peak rows, reader waits and uncovered mappings.

### Program-relative data

Translator 42 carries the identity of the next instruction through supported SGPR pair copies and constant
low-word additions. A proven in-image scalar load reads the original shader bytes. A bounds-checked raw dword
buffer descriptor over an in-image table emits that table once per program, with lane-indexed reads into it.
Escaping PC values, unproved descriptor formats, unaligned indices and out-of-image tables receive named
refusals. Physical numeric scalar addresses use the same space-96 lookup as GLOBAL. Recognized spilled user data
and named descriptor heaps retain their existing root mappings.

## 18. Physical allocation order and placed buffers

In three archived title traces, twelve unbacked placements had known full
extents. Three of those placements cross only the 256 MiB boundaries that
xmem inserted into one 11,360-page allocation. They cover 81,281,024 bytes.
The 24 MiB d16 target crosses that boundary after 65 of its 384 pages. A
57-page placement aliases its pages 35 through 91, so both placements must
see the same backing bytes.

xmem now gives an eligible physical allocation one section in hand-out
order per 1 GiB when a contiguous group can be made (Fable audit B1: 3 GiB
was never measured at title size; the largest address-opened heap measured
is 2,252 MiB). A larger allocation gets several groups; the remainder, however
small, is a group of its own, and one live page keeps its whole group pinned.
A refused group is tried again at half the size down to 256 MiB (the size
before this change; counted as `group_splits`), then 1024 pages come from
single chunks (home 0, not seen by the GPU in place). The paged worker
queues a whole-home open when it receives the creation event, or during
startup for preexisting homes, and takes homes a title thread waits for
first, then the oldest (Fable audit S2; the switch `XL_PAGED_DEMAND=0` is
the control). Its log line lists per home the waits, the longest and the
timeouts. A placed buffer that still cannot attach
logs its byte extent, physical runs, and first break. Mapping and descriptor
publication use the existing single-run path.

The host refused both tested general representations for scattered pages
(F13 and F14). P2 stopped before pinning an assembled heap. Its process
sampled system commit at 31,346,147,328 bytes before device creation and
31,439,249,408 after teardown. A separate sample after exit coincided with
the start of another GPU job, so it does not isolate retained commit.

On RTX 5080, a synthetic 710 MiB allocation opened in 313.5 ms on the
worker (442 µs/MiB). The fixture observed the pinned home 328.4 ms after
starting allocation, before mapping any pages. A placed buffer crossing
the old split matched all 639,013 words in a fenced GPU copy. Two d16
dispatches matched through both CPU aliases and preserved the canaries at
the partial-page logical end. Both module ledgers returned to baseline.
Replacing one PFN produced three runs with a first break at `+0x70000`
and left the copy and both dispatches unwritten. Shortening the UAV by
one element removed one tail write. Changing the stored half changed 37
tail words. All three controls exited 3 and recorded zero resets.

The next world run should compare the unbacked placement count against 20
and check the 24 MiB d16 target and both other archived extents. Record the
page worker's per-home opening time and the title's placement waits and
non-local residency. Measure the number of stores and GPU cost of the
newly backed lane-model dispatches of `2aab0283b6ad1e0a`.
