// bvh_test.exe: proofs for the ray tracing bench on the CPU (docs\raytracing-design.md, build steps 1 and 3).
//   1. node test: the C++ mirror (xl_bvh.h) against the SDK's software model (rt_sdkcpu), bit for bit, on random
//      synthetic nodes of every kind and on every node of the SDK-built structures, with edge-case rays;
//   2. structures: the SDK-built bottom levels and our top levels pass our validator; negative controls fail it;
//   3. traversal: our CPU traversal with the mirror and the SDK's own CPU ray query against the brute-force
//      reference, per scene, build variant and trace mode; a watertightness check on the grid;
//   4. counters and timing: node tests per second, rays per second.
// Usage: rt_test [--rays N] [--nodes N] [--quick]       (arenas from bvh_build.exe in arena_dir())
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "rt_arena.h"
#include "rt_cases.h"
#include "rt_scene.h"
#include "rt_sdkcpu.h"
#include "rt_walk.h"
#include "xl_bvh.h"

using namespace xl::rt;
using detail::f2u;
using detail::u2f;

namespace {

int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); ++g_fail; } } while (0)

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

template <class F> void parallel(uint32_t n, F f) {
    unsigned nt = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));  // the user works on this PC: at most 8 threads
    std::atomic<uint32_t> next{0};
    std::vector<std::thread> th;
    for (unsigned t = 0; t < nt; ++t)
        th.emplace_back([&] {
            for (;;) {
                uint32_t i = next.fetch_add(256);
                if (i >= n) break;
                for (uint32_t j = i; j < std::min(n, i + 256); ++j) f(j);
            }
        });
    for (auto& t : th) t.join();
}

// mirror vs SDK on one node in memory at `node_va` (64-aligned)
// The SDK's CPU model and the mirror differ by design in two places (xl_bvh.h): barycentric numerators (the
// model's lack the factor dz: compared here as model * |dz|, magnitudes only, since the model's sign rule looks at
// i_num alone), and half infinities / NaNs in box16 nodes (the model widens them to finite values): such nodes
// are not compared (`special`).
bool box16_special(const uint32_t* node) {
    for (int i = 0; i < 24; ++i) {
        uint32_t h = (node[4 + i / 2] >> (16 * (i & 1))) & 0xFFFF;
        if ((h & 0x7C00) == 0x7C00) return true;
    }
    return false;
}
bool same_as_sdk(const BvhMemory& mem, uint64_t node_va, uint32_t kind, const BvhRay& ray, bool sort, uint64_t* inactive, uint64_t* skipped = nullptr) {
    BvhDescriptor d = BvhDescriptor::traversal_default(0, sort);
    uint32_t a[4] = {0xDEAD, 0xDEAD, 0xDEAD, 0xDEAD}, b[4];
    uint64_t ptr = (node_va >> 3) | kind;
    if (!bvh_test(d, ptr, ray, mem, a, false)) { ++*inactive; return true; }
    if (kind == fmt::kBox16 && box16_special(reinterpret_cast<const uint32_t*>(node_va))) { if (skipped) ++*skipped; return true; }
    sdk_node_test(ptr, ray.origin, ray.dir, ray.inv_dir, ray.extent, sort, b);
    if (kind > fmt::kTri3 || (b[0] == 0x7F800000u && b[1] == 0x3F800000u && b[2] == 0 && b[3] == 0)) return std::memcmp(a, b, 16) == 0;
    float mx = std::fabs(ray.dir[0]), my = std::fabs(ray.dir[1]), mz = std::fabs(ray.dir[2]);
    float mmax = detail::smax(mx, detail::smax(my, mz));
    float adz = mx == mmax ? mx : my == mmax ? my : mz;
    for (int k = 2; k < 4; ++k) b[k] = f2u(u2f(b[k]) * adz);
    return a[0] == b[0] && a[1] == b[1] && (a[2] & 0x7FFFFFFFu) == (b[2] & 0x7FFFFFFFu) && (a[3] & 0x7FFFFFFFu) == (b[3] & 0x7FFFFFFFu);
}

void test_node_synthetic(uint32_t count) {
    std::printf("-- node test, synthetic nodes: mirror vs the SDK's software model, %u tests per kind\n", count);
    static uint32_t buf[64 + 16];
    uint32_t* node = reinterpret_cast<uint32_t*>((reinterpret_cast<uintptr_t>(buf) + 63) & ~uintptr_t(63));
    BvhMemory mem{[](void*, uint64_t a, uint32_t) -> const void* { return reinterpret_cast<const void*>(a); }, nullptr};
    Rng r(1234);
    const char* names[8] = {"tri0", "tri1", "tri2", "tri3", "box16", "box32", "kind6", "kind7"};
    for (uint32_t kind = 0; kind < 8; ++kind) {
        uint64_t bad = 0, inactive = 0, hits = 0, skipped = 0, lost = 0, widened = 0;
        for (uint32_t i = 0; i < count; ++i) {
            make_node(r, kind == 6 || kind == 7 ? fmt::kBox32 : kind, node);
            BvhRay ray = make_ray(r, node, kind);
            bool sort = (r.u32() & 3) != 0;
            if (!same_as_sdk(mem, reinterpret_cast<uint64_t>(node), kind, ray, sort, &inactive, &skipped)) {
                if (bad < 3) {
                    uint32_t a[4], b[4];
                    bvh_test(BvhDescriptor::traversal_default(0, sort), (reinterpret_cast<uint64_t>(node) >> 3) | kind, ray, mem, a, false);
                    sdk_node_test((reinterpret_cast<uint64_t>(node) >> 3) | kind, ray.origin, ray.dir, ray.inv_dir, ray.extent, sort, b);
                    std::printf("   differs: mirror %08x %08x %08x %08x, SDK %08x %08x %08x %08x\n", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
                    std::printf("     ray o %a %a %a d %a %a %a inv %a %a %a ext %a sort %d\n     node", ray.origin[0], ray.origin[1], ray.origin[2],
                                ray.dir[0], ray.dir[1], ray.dir[2], ray.inv_dir[0], ray.inv_dir[1], ray.inv_dir[2], ray.extent, sort);
                    for (int q = 0; q < (kind == 5 ? 28 : 16); ++q) std::printf(" %08x", node[q]);
                    std::printf("\n");
                }
                ++bad;
            }
            uint32_t o[4], x[4];
            if (bvh_test(BvhDescriptor::traversal_default(0, sort), (reinterpret_cast<uint64_t>(node) >> 3) | kind, ray, mem, o)) {
                hits += kind <= 3 ? (o[0] != 0x7F800000u) : (o[0] != 0xFFFFFFFFu);
                // the watertight default returns every child the exact model returns (and maybe more)
                bvh_test(BvhDescriptor::traversal_default(0, sort), (reinterpret_cast<uint64_t>(node) >> 3) | kind, ray, mem, x, false);
                if (kind > 3) {
                    int extra = 0;
                    for (int q = 0; q < 4; ++q) {
                        if (x[q] == 0xFFFFFFFFu) continue;
                        bool found = false;
                        for (int w = 0; w < 4; ++w) found |= o[w] == x[q];
                        if (!found) ++lost;
                    }
                    for (int q = 0; q < 4; ++q) extra += (o[q] != 0xFFFFFFFFu) - (x[q] != 0xFFFFFFFFu);
                    widened += extra > 0;
                } else if (std::memcmp(o, x, 16)) ++lost;
            }
        }
        std::printf("   %-5s %u tests, %llu differ, not compared: %llu inactive lanes, %llu box16 nodes with half inf/NaN; %llu report a hit\n",
                    names[kind], count, (unsigned long long)bad, (unsigned long long)inactive, (unsigned long long)skipped,
                    (unsigned long long)hits);
        if (kind > 3) std::printf("         watertight default: %llu tests return extra children, %llu lose one the exact model returns\n", (unsigned long long)widened, (unsigned long long)lost);
        CHECK(bad == 0, "node test %s: %llu results differ from the SDK's model", names[kind], (unsigned long long)bad);
        CHECK(lost == 0, "node test %s: the watertight test lost %llu results of the exact one", names[kind], (unsigned long long)lost);
    }
}

// every node of a structure (box nodes and leaves, both triangles of quads)
void collect_nodes(const uint8_t* base, uint64_t bvh, std::vector<uint64_t>& ptrs) {
    std::vector<uint32_t> st{*reinterpret_cast<const uint32_t*>(base + (bvh - kArenaBase) + fmt::kHdrRoot)};
    while (!st.empty()) {
        uint32_t p = st.back();
        st.pop_back();
        if (p == fmt::kInvalid) continue;
        uint64_t va = bvh + uint64_t(p >> 3) * 64;
        uint32_t kind = p & 7;
        ptrs.push_back((va >> 3) | kind);
        if (kind == fmt::kBox16 || kind == fmt::kBox32)
            for (int c = 0; c < 4; ++c) st.push_back(*reinterpret_cast<const uint32_t*>(base + (va - kArenaBase) + 4 * c));
        else if (kind == fmt::kTri0) {
            uint32_t gf = *reinterpret_cast<const uint32_t*>(base + (va - kArenaBase) + fmt::kLeafGeomFlags);
            if (gf & fmt::kGeomQuad) ptrs.push_back((va >> 3) | fmt::kTri1);
        }
    }
}

struct Loaded { ArenaInfo info; Scene scene; bool ok = false; };

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);  // CONTRIBUTING.md: heavy test jobs at low priority
    uint32_t nrays = 20000, nnodes = 400000;
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--rays") && i + 1 < argc) nrays = uint32_t(std::atol(argv[++i]));
        else if (!std::strcmp(argv[i], "--nodes") && i + 1 < argc) nnodes = uint32_t(std::atol(argv[++i]));
        else if (!std::strcmp(argv[i], "--quick")) quick = true;
    }
    if (quick) { nrays = 2000; nnodes = 50000; }
    // --debug <scene> <variant> <mode index> <ray index>: trace one ray verbosely and stop
    for (int i = 1; i + 4 < argc; ++i)
        if (!std::strcmp(argv[i], "--debug")) {
            uint8_t* b = arena_map();
            std::vector<Scene> sc = bench_scenes();
            for (const Scene& s : sc) {
                if (s.name != argv[i + 1]) continue;
                ArenaInfo info;
                if (!arena_load(arena_dir() + "/" + s.name + "." + argv[i + 2] + ".bvh", info, b)) return 2;
                uint64_t tl = (kArenaBase + info.used + 255) & ~255ull;
                build_tlas(b, tl, s, info.blas);
                TraceMode m = bench_modes()[std::atoi(argv[i + 3])];
                Ray r = bench_rays(s, nrays, 1, true)[std::atoi(argv[i + 4])];
                std::printf("ray o(%a %a %a) d(%a %a %a) t [%g %g]\n", r.o[0], r.o[1], r.o[2], r.d[0], r.d[1], r.d[2], r.tmin, r.tmax);
                g_walk_verbose = true;
                Hit h = walk_trace(b, tl, r, m, nullptr);
                g_walk_verbose = false;
                RefHit rf = reference_trace(s, r, m);
                std::printf("walk: %s\nreference: %s%s\n", describe_hit(h).c_str(), describe_hit(rf.hit).c_str(), rf.ambiguous ? " (ambiguous)" : "");
            }
            return 0;
        }
    uint8_t* base = arena_map();
    if (!base) { std::printf("FAIL: arena address taken\n"); return 1; }
    BvhMemory amem = arena_memory(base);

    test_node_synthetic(nnodes);

    // node test speed (one thread, synthetic box32 / triangle nodes in cache)
    {
        static uint32_t buf[64 + 16];
        uint32_t* node = reinterpret_cast<uint32_t*>((reinterpret_cast<uintptr_t>(buf) + 63) & ~uintptr_t(63));
        BvhMemory mem{[](void*, uint64_t a, uint32_t) -> const void* { return reinterpret_cast<const void*>(a); }, nullptr};
        Rng r(99);
        for (uint32_t kind : {uint32_t(fmt::kBox32), uint32_t(fmt::kTri0)}) {
            make_node(r, kind, node);
            std::vector<BvhRay> rays(4096);
            for (auto& ray : rays) { ray = make_ray(r, node, kind); for (int k = 0; k < 3; ++k) if (std::isnan(ray.dir[k])) ray.dir[k] = 1; ray.origin[0] = 0.5f; }
            uint32_t sink = 0, o[4];
            double t0 = now();
            const uint32_t reps = 400;
            for (uint32_t k = 0; k < reps; ++k)
                for (const BvhRay& ray : rays) { bvh_test(BvhDescriptor::traversal_default(), (reinterpret_cast<uint64_t>(node) >> 3) | kind, ray, mem, o); sink += o[0]; }
            double dt = now() - t0;
            std::printf("-- node test speed, C++ mirror, one thread, %s: %.1f M tests/s (%u)\n", kind == fmt::kTri0 ? "triangle" : "box32",
                        reps * 4096.0 / dt / 1e6, sink & 1);
        }
    }

    // ---- structures ----
    std::vector<Scene> scenes = bench_scenes();
    const char* variants[] = {"trace", "build", "memory", "update"};
    std::vector<TraceMode> modes = bench_modes();
    std::printf("-- structures: SDK-built bottom levels and our top levels, validated\n");
    uint64_t total_node_tests = 0, total_rays = 0;
    double walk_time = 0, sdk_time = 0;
    uint64_t sdk_rays = 0;
    for (const Scene& s : scenes) {
        for (const char* v : variants) {
            ArenaInfo info;
            std::string path = arena_dir() + "\\" + s.name + "." + v + ".bvh";
            if (!arena_load(path, info, base)) { CHECK(false, "cannot load %s (run bvh_build.exe first)", path.c_str()); continue; }
            std::vector<std::string> errs;
            BvhStats bs;
            for (size_t b = 0; b < info.blas.size(); ++b) {
                BvhStats one;
                validate_blas(base, info.blas[b].address, s.blases[b], one, errs);
                bs.box16 += one.box16; bs.box32 += one.box32; bs.leaves += one.leaves; bs.quads += one.quads; bs.prims += one.prims;
                bs.dropped_degenerate += one.dropped_degenerate; bs.split_refs += one.split_refs; bs.winding_flips += one.winding_flips; bs.scaled += one.scaled; bs.bytes += one.bytes;
                bs.depth = std::max(bs.depth, one.depth);
            }
            // our top level right after the arena's used part
            uint64_t tlas = (kArenaBase + info.used + 255) & ~255ull;
            uint64_t tsize = build_tlas(base, tlas, s, info.blas);
            BvhStats ts;
            validate_tlas(base, tlas, s, info.blas, ts, errs);
            std::printf("   %-6s %-6s bottom: %u box16 %u box32 %u leaves (%u quads) %u prims (%u degenerate left out), %u split refs, depth %u, %s%u winding flips, %.0f bytes/prim; top: %u boxes %u instances %llu bytes%s\n",
                        s.name.c_str(), v, bs.box16, bs.box32, bs.leaves, bs.quads, bs.prims, bs.dropped_degenerate, bs.split_refs, bs.depth,
                        bs.scaled ? "scaled local space, " : "", bs.winding_flips, double(bs.bytes) / std::max(1u, bs.prims), ts.box32,
                        ts.instances, (unsigned long long)tsize, errs.empty() ? "" : "  INVALID");
            for (size_t e = 0; e < errs.size() && e < 8; ++e) std::printf("      %s\n", errs[e].c_str());
            CHECK(errs.empty(), "%s/%s: %zu validator errors", s.name.c_str(), v, errs.size());

            // node test on every node of the structures, random rays: mirror vs SDK
            {
                std::vector<uint64_t> ptrs;
                for (auto& b : info.blas) collect_nodes(base, b.address, ptrs);
                collect_nodes(base, tlas, ptrs);
                Rng r(77);
                uint64_t bad = 0, inactive = 0, n = 0;
                float ext = 0;
                for (int k = 0; k < 3; ++k) ext = std::max({ext, std::fabs(s.lo[k]), std::fabs(s.hi[k])});
                for (uint64_t p : ptrs) {
                    uint32_t kind = uint32_t(p & 7);
                    if (kind == fmt::kInstance) continue;
                    const uint32_t* node = reinterpret_cast<const uint32_t*>((p >> 3) << 6);
                    for (int k = 0; k < 16; ++k) {
                        BvhRay ray = make_ray(r, node, kind);
                        if (r.u32() & 1) for (int q = 0; q < 3; ++q) { ray.origin[q] = r.range(-ext, ext); ray.dir[q] = r.range(-1, 1); ray.inv_dir[q] = 1.0f / ray.dir[q]; }
                        ++n;
                        if (!same_as_sdk(amem, (p >> 3) << 6, kind, ray, (r.u32() & 3) != 0, &inactive)) ++bad;
                    }
                }
                CHECK(bad == 0, "%s/%s: node tests on built nodes: %llu of %llu differ from the SDK", s.name.c_str(), v, (unsigned long long)bad,
                      (unsigned long long)n);
                if (!std::strcmp(v, "trace"))
                    std::printf("      node tests on its %zu built nodes: %llu, %llu differ from the SDK\n", ptrs.size(), (unsigned long long)n,
                                (unsigned long long)bad);
            }
            if (!errs.empty()) continue;

            // ---- traversal against the reference ----
            std::vector<Ray> rays = bench_rays(s, nrays, 1, true);
            for (const TraceMode& m : modes) {
                if (std::strcmp(v, "trace") && std::strcmp(m.name, "closest") && std::strcmp(m.name, "anyhit")) continue;  // all modes on one variant
                std::vector<RefHit> ref(rays.size());
                parallel(uint32_t(rays.size()), [&](uint32_t i) { ref[i] = reference_trace(s, rays[i], m); });
                std::vector<Hit> wh(rays.size());
                std::atomic<uint64_t> tests{0};
                double t0 = now();
                parallel(uint32_t(rays.size()), [&](uint32_t i) {
                    uint64_t nt = 0;
                    wh[i] = walk_trace(base, tlas, rays[i], m, &nt);
                    tests += nt;
                });
                walk_time += now() - t0;
                total_node_tests += tests;
                total_rays += rays.size();
                uint32_t wbad = 0, wamb = 0, sbad = 0, samb = 0, hits = 0, same_bits = 0, sdk_n = 0;
                for (size_t i = 0; i < rays.size(); ++i) {
                    int c = compare_hit(ref[i], wh[i], m, s, rays[i]);
                    if (ref[i].hit.status) ++hits;
                    if (c == 1) {
                        if (wbad < 3) std::printf("      walk differs (%s, ray %zu): got %s, reference %s\n", m.name, i, describe_hit(wh[i]).c_str(), describe_hit(ref[i].hit).c_str());
                        ++wbad;
                    } else if (c == 2) ++wamb;
                }
                // the SDK's CPU ray query (single-threaded): on a share of the rays
                uint32_t step = quick ? 1 : std::max<uint32_t>(1, uint32_t(rays.size() / 5000));
                // its any-hit stand-in looks at parity only: its barycentrics lack the factor dz (xl_bvh.h)
                TraceMode ms = m;
                ms.bary_rule = false;
                double t1 = now();
                for (size_t i = 0; i < rays.size(); i += step) {
                    uint32_t it = 0;
                    Hit h = sdk_trace(tlas, rays[i], ms, &it);
                    ++sdk_n;
                    RefHit r2 = m.anyhit ? reference_trace(s, rays[i], ms) : ref[i];
                    int c = compare_hit(r2, h, ms, s, rays[i], false);
                    if (c == 1) {
                        if (sbad < 3) std::printf("      SDK differs (%s, ray %zu): got %s, reference %s\n", m.name, i, describe_hit(h).c_str(), describe_hit(ref[i].hit).c_str());
                        ++sbad;
                    } else if (c == 2) ++samb;
                    if (!m.anyhit && std::memcmp(&h, &wh[i], 24) == 0 && h.front == wh[i].front) ++same_bits;  // all but barycentrics
                }
                sdk_time += now() - t1;
                sdk_rays += sdk_n;
                std::printf("   %-6s %-6s %-30s %6zu rays (%5u hit): walk %u wrong %u ambiguous-diff | SDK %5u rays %u wrong %u ambiguous-diff, %5.1f%% identical to walk (all but barycentrics, closest-hit modes)\n",
                            s.name.c_str(), v, m.name, rays.size(), hits, wbad, wamb, sdk_n, sbad, samb, 100.0 * same_bits / std::max(1u, sdk_n));
                CHECK(wbad == 0, "%s/%s/%s: our traversal disagrees with the reference on %u rays", s.name.c_str(), v, m.name, wbad);
                CHECK(sbad == 0, "%s/%s/%s: the SDK's traversal disagrees with the reference on %u rays", s.name.c_str(), v, m.name, sbad);
            }
            // watertightness on the grid: rays aimed at interior vertices and edge points must hit
            if (s.name == "grid") {
                Rng r(5);
                uint32_t miss_w = 0, miss_s = 0, miss_x = 0, n = 0;
                for (int i = 0; i < 20000; ++i) {
                    int gx = int(r.u32() % 31) - 15, gy = int(r.u32() % 31) - 15;
                    float tx = gx * 0.5f + ((r.u32() & 1) ? 0.25f * (r.u32() % 2) : 0.0f), ty = gy * 0.5f;
                    if (r.u32() & 1) std::swap(tx, ty);
                    Ray ray{{r.range(-5, 5), r.range(-5, 5), r.range(0.5f, 5)}, 0, {0, 0, 0}, 1e30f};
                    ray.d[0] = tx - ray.o[0]; ray.d[1] = ty - ray.o[1]; ray.d[2] = -ray.o[2];
                    TraceMode m{0, 0x01 | 0x02, false, "w"};
                    ++n;
                    Hit hw = walk_trace(base, tlas, ray, m, nullptr);
                    // the vertical copy (instance 1) may be in front; any hit at t <= 1 counts, a miss is a crack
                    if (!hw.status || hw.t > 1.0001f) {
                        if (miss_w < 3) std::printf("      crack: o (%g %g %g) target (%g %g 0): %s\n", ray.o[0], ray.o[1], ray.o[2], tx, ty, describe_hit(hw).c_str());
                        ++miss_w;
                    }
                    if (i % 4 == 0) { Hit hs = sdk_trace(tlas, ray, m, nullptr); if (!hs.status || hs.t > 1.0001f) ++miss_s; }
                    Hit hx = walk_trace(base, tlas, ray, m, nullptr, false);
                    if (!hx.status || hx.t > 1.0001f) ++miss_x;
                }
                std::printf("   grid   %-6s watertight: %u rays at shared vertices and edges: %u cracks (walk, watertight box test), %u (walk, the SDK model's box test), %u (SDK CPU traversal, every 4th ray)\n", v, n, miss_w, miss_x, miss_s);
                CHECK(miss_w == 0, "grid/%s: rays through shared edges or vertices miss", v);
            }
            // negative controls (once): a shrunk box and a wrong parent entry must be found; a broken remap must
            // show in the barycentrics against the reference
            if (s.name == "mixed" && !std::strcmp(v, "trace")) {
                std::vector<std::string> e1, e2;
                BvhStats x;
                uint64_t b0 = info.blas[0].address;
                uint32_t root = *reinterpret_cast<uint32_t*>(base + (b0 - kArenaBase) + fmt::kHdrRoot);
                uint8_t* rn = base + (b0 - kArenaBase) + uint64_t(root >> 3) * 64;
                std::vector<uint8_t> save(rn, rn + 128);
                // shrink child 0's box: max.x of box 0 lowered (box16: halves; box32: floats)
                if ((root & 7) == fmt::kBox32) { float f; std::memcpy(&f, rn + 16 + 12, 4); f -= 0.25f * std::fabs(f) + 0.01f; std::memcpy(rn + 16 + 12, &f, 4); }
                else { uint16_t h; std::memcpy(&h, rn + 16 + 6, 2); h = uint16_t(h - 0x0400); std::memcpy(rn + 16 + 6, &h, 2); }
                validate_blas(base, b0, s.blases[0], x, e1);
                std::memcpy(rn, save.data(), 128);
                CHECK(!e1.empty(), "negative control: a shrunk box was not found by the validator");
                // parent entry of child 0 of the root replaced
                uint32_t c0 = *reinterpret_cast<uint32_t*>(rn);
                uint32_t e = *reinterpret_cast<uint32_t*>(base + (b0 - kArenaBase) + fmt::kHdrElements);
                int32_t p = int32_t(*reinterpret_cast<uint32_t*>(base + (b0 - kArenaBase) + fmt::kHdrParents));
                int64_t off = 4 * (int64_t(c0 >> 3) - (int64_t(e / 64) - p / 4));
                bool c0_box = (c0 & 7) == fmt::kBox16 || (c0 & 7) == fmt::kBox32;
                if (c0_box) {
                    uint32_t* pe = reinterpret_cast<uint32_t*>(base + (b0 - kArenaBase) + off);
                    uint32_t keep = *pe;
                    *pe = c0;
                    x = BvhStats{};
                    validate_blas(base, b0, s.blases[0], x, e2);
                    *pe = keep;
                    CHECK(!e2.empty(), "negative control: a wrong parent entry was not found by the validator");
                }
                // remap bytes of every leaf of bottom level 0 rotated: barycentrics must disagree
                std::vector<uint64_t> ptrs;
                collect_nodes(base, b0, ptrs);
                std::vector<std::pair<uint32_t*, uint32_t>> keep;
                for (uint64_t q : ptrs)
                    if ((q & 7) == 0) {
                        uint32_t* rm = reinterpret_cast<uint32_t*>(((q >> 3) << 6) + fmt::kLeafRemap);
                        keep.push_back({rm, *rm});
                        uint32_t v2 = 0;
                        for (int t = 0; t < 2; ++t) { uint32_t b = (*rm >> (8 * t)) & 0xF; uint32_t I = b & 3, J = (b >> 2) & 3; v2 |= (J | (I << 2)) << (8 * t); }
                        *rm = (*rm & 0xFFFF0000u) | v2;
                    }
                TraceMode m = modes[0];
                uint32_t wrong = 0;
                for (size_t i = 0; i < rays.size(); ++i) {
                    Hit h = walk_trace(base, tlas, rays[i], m, nullptr);
                    RefHit rf = reference_trace(s, rays[i], m);
                    if (compare_hit(rf, h, m, s, rays[i]) == 1) ++wrong;
                }
                for (auto& k : keep) *k.first = k.second;
                std::printf("   negative controls: shrunk box -> %zu validator errors, wrong parent -> %zu, swapped remap -> %u wrong rays\n", e1.size(),
                            e2.size(), wrong);
                CHECK(wrong > 0, "negative control: a swapped barycentric remap was not seen against the reference");
            }
        }
    }
    std::printf("-- traversal speed: walk (C++ mirror, %u threads) %.2f M rays/s, %.1f node tests per ray, %.1f M node tests/s; SDK CPU ray query (1 thread) %.3f M rays/s\n",
                std::min(8u, std::thread::hardware_concurrency()), total_rays / std::max(1e-9, walk_time) / 1e6, double(total_node_tests) / std::max<uint64_t>(1, total_rays),
                total_node_tests / std::max(1e-9, walk_time) / 1e6, sdk_rays / std::max(1e-9, sdk_time) / 1e6);
    arena_unmap();
    std::printf("bvh_test: %s (%d failures)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail ? 1 : 0;
}
