# DirectStorage: workload, compatibility, design (branch `dstor`, 2026-11-29)

Measured on the user's PC (9800X3D, RTX 5080, game on a Samsung 980 PRO NVMe). Tools: `run\dstor_lab.exe`
(`src\xcrdapi\dstor_lab*.cpp`), the counters of `xcrdapi.dll` (`dstorage workload / latency / destinations` lines)
and `GULFSTREAM_DSTORAGE_CSV=<file>` (one record per request). Derived data (CSVs, sample cache) lie outside the tree
(`xl-scratch\dstor`, `cache\dstor-sample`). No game data and no SDK text in this document.

## 1. The workload (game start-up, 45 s runs, main's modules)
| | |
|---|---|
| requests | 9,769 in 3.3-3.8 s (first to last), 0 failed |
| bytes | 389 MiB read, 651 MiB out; zlib 6,509 requests (209 -> 471 MiB, 2.25:1), plain 3,260 (180 MiB); BCPack 0, swizzle 0, page lists 0 |
| submissions | 329; requests per submission p50 1, p90 16-18, p99 480, max 3,676 (one batch: the shader archive) |
| waiting | the title polls status arrays in a loop: 7-25 million polls, all but ~330 answered "not yet": completions ARE on its critical path while loading |
| latency (ms, p50/p90/p99) | enqueue to done 9-12 / 106 / 147; submit to start 6-8 / 90-104 / 123-136 (queueing behind the 3,676-request batch: CPU decode bound, ~230 MiB at ~1.8 ms/MiB on 4 workers); read 2-3 / 5-9 / 18; status visible to the title 0.1 / 2 / 22-74 |
| destinations | SHARED_WC 3,676 (230 MiB, shaders, 64 KiB each), SHARED_CACHED 4,745 (152 MiB), CPU_PAGED 1,028 (128 MiB, textures.pak zlib up to 18 MiB per stream, mapped pages), not XMem 320 (142 MiB, audio plain) |
| CPU | workers 950-1,220 ms = 1.5-1.9 ms per MiB out (inflate is ~90 % of it); ReadFile issue 9-13 us per read |
| coalescable | 6,941 of 9,769 requests start < 4 KiB after another one's end in the same file |

Destinations today are all CPU-visible title memory; nothing of the start-up is a GPU-only resource yet (the
shader bytes in SHARED_WC are read by our CPU translator). Frame-time impact in the game could not be measured:
the title only paces 30 Hz loading frames and the d3d12_xs frame report is not written when xlaunch ends a run.

## 2. The archives (read-only sampling: `dstor_lab scan`, 12 windows of 16 MiB per archive, zlib headers on 16-byte
steps that inflate with a right Adler-32)
| archive | size GiB | zlib share | ratio | zlib GiB -> out GiB |
|---|---:|---:|---:|---|
| levels.pak | 70.9 | 95 % | 2.05 | 67.2 -> 137.8 |
| data\ttdb\*.ttpf (57 texture packs; 4 sampled) | 57.9 | ~62 % | 1.8 | ~35.9 -> ~64.6 |
| pack\core_bvh4 | 7.7 | 91 % | 17.0 | 7.0 -> 119.2 |
| navmeshes.pak | 6.2 | 93 % | 2.94 | 5.8 -> 17.0 |
| anim.pak / packs.pak | 4.1 / 4.5 | 96 / 86 % | 2.0 / 2.1 | 3.9 -> 7.9 / 3.8 -> 8.1 |
| pack\story000 | 18.6 | 19 % | 1.33 | 3.6 -> 4.8 |
| audio.pak / movies.pak / core_restofworld | 26.6 / 8.2 / 1.2 | 0 % | | plain (XMA/Opus, Bink, other) |
| data, shaders, textures, common, script, minigame | 2.3 | 30-85 % | 1.8-8.9 | 1.0 -> 2.6 |
| **total** | **~208** | **~62 %** | | **~128 GiB zlib -> ~362 GiB** |
The RPF tables of contents are encrypted; streams were found by content, so per-file request sizes beyond the run
are distributions of found streams (p50 out 32-512 KiB in levels/ttpf, max 32 MiB). The non-zlib rest of the
texture packs (~38 %) may be uncompressed or BCPack (headerless; not identifiable without the format).

## 3. Compatibility verdict
- **GDeflate / Zstd are not what the title stores.** The public PC SDK here (DirectStorage 1.3.0) has GDeflate only
  (plus app-defined CPU formats); no Zstd.
- **Transcoded GDeflate cache** (measured on the run's 6,509 streams, 471 MiB raw): GDeflate = 0.997 of the zlib
  size (0.993 best ratio); encode 57 ms CPU per MiB raw (default level; 96 best). Read back through the PC runtime
  into a GPU buffer (driver metacommand, support flags 0x19): **file -> GPU 3.3-3.8 GB/s out at 0.40 ms CPU per MiB**,
  memory -> GPU 9.3 GB/s at ~0.1 ms/MiB, all bytes right. Our CPU path: inflate 2.2 GB/s on 4 threads at
  1.6-1.8 ms/MiB (+ an upload for GPU destinations). The runtime's CPU GDeflate is worse than our zlib (4.2 ms/MiB;
  codec single thread 353 MB/s vs our 650 MB/s), so GDeflate only for GPU destinations. **Full cache: ~128 GiB of
  disk** (D: has 912 GiB free), **~6 CPU-hours to encode** (~45 min wall on 8 threads) -> only lazily, per stream on
  first use, and only for streams that land in GPU-only memory. Sample cache: `cache\dstor-sample\sample.gdf`, 207.5 MiB.
- **GPU deflate decoder for the title's zlib streams**: feasible in principle (streams are independent, 64 KiB-4 MiB,
  thousands per batch; one stream per thread or per wave), would avoid the 128 GiB cache. NOT prototyped yet
  (interrupted); it is the measurement to do next (one-thread-per-stream compute shader over the run's 6,509
  streams, compare with 3.6 GB/s of GDeflate and 2.2 GB/s CPU).
- **GPU BCPack**: no format description in the SDK docs (only BCPack.dll / XBTC). The archived an earlier layer project
  reverse-engineered it (12-16 interleaved rANS lanes, back references to the last 256 blocks + dictionaries), so a
  GPU decoder is possible (lanes parallel, blocks partly serial) but large; the title issued 0 BCPack requests so far.
  BCPack.dll on the CPU: 35-75 MB/s.

**Recommendation**: keep CPU zlib for CPU destinations (nothing beats it). For GPU-only destinations (once
vramhome lands): first measure a GPU zlib decoder; if it reaches >= 2 GB/s, decode zlib on the GPU with no cache;
otherwise a lazy GDeflate cache of GPU-destination streams only (user decides the disk budget, up to ~128 GiB).

## 4. Reads (`dstor_lab reads`, the run's 9,769 reads, 64 in flight)
| | wall | CPU per MiB | issue per read |
|---|---:|---:|---:|
| through the cache (warm) | 201 ms | 0.28 ms | 10 us |
| unbuffered | 254 ms | 0.30 ms | 18 us |
| unbuffered, adjacent reads merged to 1 MiB | 154 ms | 0.19 ms | 6,745 reads |
| cold (random places in levels.pak), cache / unbuffered | 163 / 207 ms | 0.32 / 0.33 ms | |
Unbuffered reads (`GULFSTREAM_DSTORAGE_UNBUFFERED=1`, built and tested) bring nothing here and in the game made the
start-up 5.5 s instead of 3.7 s (reads up to 0.8 s: the title reads the same archives through the cache, and a
non-cached read of a file with cached pages must first get them checked/written). Default off.
Coalescing would save ~45 ms CPU per start-up (not built: ~4 % of the workers' CPU).

## 5. Workers and the frame (`dstor_lab frame`, 4 logical processors, 60 Hz render thread with 8 ms work, 2 busy
threads, the replay polling like the title)
| workers / polling | frame work p99 / max | frames over 16.7 ms |
|---|---|---|
| normal priority, plain polls | 27-44 / 42-62 ms | 23-30 |
| below normal, plain polls | 30 / 78 ms (noisy) | 24 |
| normal, polite polls | 25 / 39 ms | 13 |
| **below normal, polite polls (default now)** | **12-13 / 25-30 ms** | **2-3** |
Replay time unchanged (3.73 s). Game: start-up streaming 3,307-3,494 ms vs 3,723-3,765 ms (control), status p90 ~2 ms.

## 6. What is built (commit 91fbb72 on `dstor`)
- Counters: submissions and sizes, polls, latencies (histograms), destinations by class, workers' CPU, read issue time;
  `GULFSTREAM_DSTORAGE_CSV`. Exports `XlDStorageTestCounters2`.
- Polite polling in `IsComplete`/`GetHResult` (`_mm_pause`, `SwitchToThread` after 256 pending polls in a row;
  thread-local counts); `GULFSTREAM_DSTORAGE_POLL_YIELD=0` off.
- Workers below normal (`GULFSTREAM_DSTORAGE_PRIORITY`), `GULFSTREAM_DSTORAGE_FLIGHTS` (16..1024, default 256).
- Unbuffered reads as a switch (second handle per file, sector-aligned widened staged reads, direct only when aligned).
- `xcrdapi_test`: 2001 checks, 0 failed (new: workload counters + polling yields; the unbuffered path in a child process).
- System commit before/after each game run unchanged within the noise of other agents' jobs; no nvlddmkm events.

## 7. Design for direct-to-GPU (not built; for when vramhome lands)
xcrdapi exports a registration the graphics module calls once it has its host device:
`xl_dstor_set_gpu_provider({device, resolve(address, size) -> {ID3D12Resource*, offset, gpu_only}, written(address,
size, fence, value)})`. Per request, if the destination resolves to a GPU-only VRAM home: uncompressed and GDeflate
(cached) requests go to a PC DirectStorage queue (file -> buffer, its staging and copy queue, GPU decompression),
batched per title submission, with `EnqueueSignal` of a host fence instead of a CPU wait; the title's status/fence
entries retire when that fence passes (checked by the retiring worker, no thread per request). zlib for GPU-only
destinations: CPU inflate into an upload ring + one copy per batch, or the GPU zlib decoder (section 3). Textures
in console tiling land as raw bytes; the GPU de-tiler (branch detile) runs after. CPU-visible destinations stay on
the present path (read straight into place / inflate into place).

## 8. Next steps
1. GPU zlib decoder prototype (HLSL, one stream per thread, the run's 6,509 streams) -> decides cache vs no cache.
2. The provider interface of section 7 with d3d12_xs/vramhome; GPU-destination counters in the world.
3. Measure in the world (more requests; BCPack/swizzle?) with `GULFSTREAM_DSTORAGE_CSV`; frame-time p99 needs the
   d3d12_xs frame report at the end of an xlaunch run.

## 9. Audit of 2026-11-29, findings 3 and 4 (branch `cache2`, 2026-11-30)
- **Polite polling counts only back-to-back polls** (finding 3). A pending poll more than 30 us after the thread's
  previous one starts a new run (time-stamp counter, calibrated once at engine start). A thread that looks at a
  pending status a few times per frame is never made to give its slice away; a spinning loop still is.
  `xcrdapi_test`: 1,600 sparse pending polls gave 6 slices away before, 0 after; 4,096 back-to-back ones still 15-16.
  The audit's harness (`polltest`, 8 polls per 3 ms frame with a below-normal competitor on the same processor):
  before 7-13 of 1,200 frames over 200 us (worst 4-23 ms), after 0-2, the same as with `POLL_YIELD=0` (noise).
- **Worker priority** (finding 4), 40 s game runs with cold pipelines (`XL_PIPELINE_SALT` new per run, 14 builder
  threads below normal), enqueue to done max:
  | workers | runs | max (ms) | mean (ms) |
  |---|---|---|---|
  | below normal (-1, the old default) | 3 | 406, 230, 3,031 | 35, 32, 951 |
  | normal (0) | 5 | 152, 147, 156, 149, 477 | 33, 33, 34, 32, 105 |
  | below normal, raised to normal while the title waits (`GULFSTREAM_DSTORAGE_BOOST_MS=4`) | 5 | 800, 148, 148, 151, 1,228 | 107, 33, 33, 35, 122 |
  The ~147 ms is the queue behind the 3,676-request shader batch (CPU decode bound, section 1); runs over it had a
  start-up streaming span of 29-36 s instead of 10-20 s. Frame times while pipelines were built: no cost of normal
  workers visible (p99 34.9-38.2 ms in 4 of 5 runs at 0). **Default now: normal, at most half the logical
  processors as workers (4 by default)**: bounded, and nothing of equal or lower priority can starve a waiting title.
  `GULFSTREAM_DSTORAGE_PRIORITY=-1` gives below normal with the boost (raised when a title thread spins 256 polls on a
  pending status or a ready request waited 4 ms; lowered when the engine runs empty; counted in the workload line).
