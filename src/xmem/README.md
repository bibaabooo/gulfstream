# xmem: the console's memory calls on the host

The module's design, measurements and state are in `docs\unified-memory-design.md` (sections 1-15) and the
"Memory" section of the top-level `README.md`; the interface for other modules is `src\common\xl_mem.h`; the
harness is `xmem_test.cpp` (`run\xmem_test.exe`). This file only lists what a newcomer needs to find things.

## Files
| File | What |
|---|---|
| `xmem.cpp` | the module: physical pages (2 MiB chunks, page groups, range homes), ranges and their tables, mappings (one view per 64 KiB unit, 256 address stripes), the fault handler, the journal, ledger / audit / governor, the title's import patches (`VirtualFree`, `VirtualProtect`), the kernel-read doors (`NtReadFile`, `NtReadFileScatter` in kernelbase's and kernel32's imports), and X4 (below) |
| `xmem.def` | the console exports the title imports (`XMem*`); the `xl_mem_*` calls are exported by `XL_MEM_API` |
| `xmem_test.cpp` | `test [name]`, `stress [s]`, `bench [s]`, `bench1`, `probe`, `race [s] [sparse|control]` |

For grouped physical allocations, one section stores the page numbers in hand-out order, at most 1 GiB a group
(Fable audit B1, 2026-12-03; 3 GiB was never measured at title size). The group threshold is 16 MiB. Larger
allocations use several groups; the remainder is a group of its own. If xmem cannot make a group, it tries again at
half the size down to 256 MiB (`group_splits` in the stats line), then returns 1024 pages from single chunks and
counts that fallback (`group_failures`). `xmem_test test groups` walks both sides of the former 256 MiB split,
verifies the common section offset and the group release, the 1 GiB cap (16,484 pages: 512 + 4 chunks) and the
halving with injected refusals (`XL_MEM_TEST_FAIL_GROUP`).

## The title's VirtualProtect: no uncached or write-combined pages (branch drainfix, 2026-12-02)
`title_VirtualProtect` passes the title's protection to the host without `PAGE_NOCACHE` / `PAGE_WRITECOMBINE` and the
console's GPU bits (`protect & 0x1ff`, `PAGE_NOACCESS` if nothing is left), as `virtual_alloc` does for
allocations (XCL comparison, `xl-scratch\claude-xcluma\REPORT.md` item 4; XCL's 5f3e7250, no code taken). Before, the
raw value reached the host on the mappable, unbooked and unpinned-section paths: on a title view the host refused it
(error 87, the title's call failed), elsewhere the pages became uncached. A value without those bits passes unchanged
(one test); the book-keeping paths (pinned pools, providers) keep the title's value. Memory that is not xmem's (the
title's image, stacks) gets the raw value as before (audit N5: bits such as PAGE_TARGETS_INVALID stay). Counted:
`xl_mem_stats::title_protect_uncached` (calls with 0x600), in the `xmem (end): homes: ...` line. `XL_MEM_PROTECT_RAW=1`
passes the raw value as before (the control). Test `xmem_test test protect_uncached` (build.cmd; the control fails).

## X4: the CPU write watch (design 15; steps B1-B3 built on branch `x4b`, 2026-11-30; audit fixes 15.8)
What a CPU-filled texture needs from memory: every title CPU view of a physical page is known (the reverse map,
`g_phys.rev`, 4 bytes a page plus 8-byte nodes for pages shown at 2+ addresses), and a page can be armed
(`xl_mem_watch_add`): its views become read-only per 64 KiB, the first write faults once into `on_fault`, which writes
one `XL_MEM_CPU_DIRTY` journal entry, lifts that view and lets the write run. `xl_mem_watch_end` takes the count back;
at 0 the views get the title's protection back. Kernel writes are intervals (D22 after the audit): every `NtReadFile*`
of the process (patched once in kernelbase.dll and kernel32.dll, so ReadFile, fread, Bink's and our own reads) counts
the pages its buffer shows as "kernel write in flight" in the watch word before the call and takes the count back
after it; meanwhile no view of the page is armed, and the end writes one entry for a page with a watch count. A read
that returns pending leaves its pages counted for good (`kPending`, never armed again; counted `kernel_pending`).
Socket receives and IoRing reads are not seen. `GULFSTREAM_XMEM_KREADS=0` leaves the doors unpatched (A/B). The title's own `VirtualProtect` of a view makes it unwatchable until
the view goes (only if the host accepted the call). A page really freed loses `kArmed` (its next owner pays no fault).
Step C (`src\d3d12_xs\xs_texture.cpp`) is the user: it arms the pages of every texture it reads (design 15.9).

Counters: `xl_mem_get_watch_stats` (and the end lines `xmem kernel reads (end): ...` always and `xmem watch (end): ...` when
anything was watched; the first arm logs where xmem's vectored handler stands among the process's handlers); ledger rows
`watch.pages`, `watch.rev_nodes`; the audit checks reverse map = title view bytes / 64 KiB, counted pages, `kWatch`
only on a view of a counted page, and asks the host about a sample of writable views.

Tests: `xmem_test test rev` (B1), `test watch` (every B2 test: `watch_basic`, `watch_newview`, `watch_remap`,
`watch_free_reuse`, `watch_pairs`, `watch_cluster`, `watch_lazy`, `watch_title_protect`, `watch_storm`, `watch_race`,
`watch_neg`), `test watch_kernel` (B3), `test audit_x4` (the audit's repros and the fixes' own tests: `audit_x4_kernel_race`,
`_unbuffered`, `_fread`, `_protect_refused`, `_refused` (injected refusals: `XL_MEM_TEST_FAIL_PROTECT`), `_free_disarm`;
part of the plain `test` run), `race <s>` (longer; `sparse` writers, or the `control` that must FAIL), and the paged
block of `xmem_vram_test` (a page of a group opened as a host heap, armed). Numbers: design 15.8.

Rules for code here (15.3): the order is `kArming` of a page -> the stripe of a view -> a rev lock (leaf; the node
pool's lock is never held with it). `kArming` is waited for by spinning, a few yields, then `WaitOnAddress` (bounded).
An armer (add) takes a stripe only by `TryAcquire` with a short back-off and leaves the view alone if it stays taken
(the page counts as written); `end` waits for it. The handler takes one stripe shared and nothing else, no allocation,
no log, keeps the thread's last error, and keeps `kWatch` when the host refuses its lift (8 tries, then the title's).
Nobody touches title memory under a stripe. Every title view is made in `materialize` (which calls `view_born`) and
unmapped in `title_view_unmap`; a new path that makes or unmaps a title view must go through them.

Open (2026-11-30, afternoon): the `xmem_vram_test` step-B hang of the morning was not X4's: it fell inside another
agent's game runs that held ~12 GiB of VRAM (the layer's VRAM limit was 1.8 GiB at step B); alone on the GPU 3 of 3
passed with this module, 1 of 1 with main's; the test now skips step B below a 4 GiB VRAM limit (design 15.9). Step C
(`src\d3d12_xs\xs_texture.cpp`, design 15.9) arms the pages of every texture read and re-uploads what the title's CPU
writes: ~147 watch faults per video frame in the game. The handler's longest faults there (48.6 ms, once 477 ms; stripe
waits > 20 us) are not attributed yet.
