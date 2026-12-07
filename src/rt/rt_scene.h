// rt_scene.h: the ray tracing bench (step 1 of docs\raytracing-design.md): our own scenes, ray sets and a
// brute-force reference for closest-hit and any-hit answers. No game data, no SDK code; plain C++ so that the
// SDK-header side (rt_sdkbuild.cpp, rt_sdkcpu.cpp) and the host-D3D12 side (rt_gputest.cpp) share it.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace xl::rt {

// DXR's ray and instance flags (public values, as in the public D3D12 headers).
enum : uint32_t {
    kRayForceOpaque = 0x1, kRayForceNonOpaque = 0x2, kRayAcceptFirst = 0x4, kRaySkipClosest = 0x8,
    kRayCullBack = 0x10, kRayCullFront = 0x20, kRayCullOpaque = 0x40, kRayCullNonOpaque = 0x80,
};
enum : uint32_t { kInstCullDisable = 0x1, kInstFrontCCW = 0x2, kInstForceOpaque = 0x4, kInstForceNonOpaque = 0x8 };

struct Geometry {
    std::vector<float> v;       // xyz per vertex
    std::vector<uint32_t> idx;  // three per triangle
    bool opaque = true;
    bool idx16 = false;         // stored as R16_UINT for the builders
};
struct Blas { std::vector<Geometry> geoms; };
struct Instance {
    float m[12];        // object-to-world, 3x4 row-major (DXR's Transform)
    uint32_t id = 0;    // InstanceID (24 bits)
    uint32_t mask = 0xFF;
    uint32_t flags = 0;
    uint32_t contrib = 0;
    uint32_t blas = 0;
};
struct Scene {
    std::string name;
    std::vector<Blas> blases;
    std::vector<Instance> instances;
    float lo[3], hi[3];  // world bounds (for ray generation)
};

struct Ray { float o[3]; float tmin; float d[3]; float tmax; };  // = the HLSL RayIn layout
struct Hit {                                                       // = the HLSL HitOut layout (48 bytes)
    uint32_t status;     // 0 none, 1 triangle
    float t;
    uint32_t inst_id, inst_index, prim, geom;
    float bary[2];
    uint32_t front;
    uint32_t pad[3];
};

// How a ray set is traced: uniform flags and mask (the console's HT traversal needs them uniform) and the
// any-hit stand-in for non-opaque triangles: accept when ((primitive ^ instance id) & 1) == 0 and b.x + b.y < 0.75.
struct TraceMode {
    uint32_t flags = 0;
    uint32_t mask = 0xFF;
    bool anyhit = false;  // false: non-opaque triangles are accepted as they come (no candidate loop)
    const char* name = "";
    bool bary_rule = true;  // false: the stand-in looks at the parity only (for the SDK's CPU model, whose
                            // barycentrics are off by dz, see xl_bvh.h)
};

std::vector<Scene> bench_scenes();
// rays: a deterministic set per scene: random, aimed at vertices and edges, axis-aligned, parallel to faces,
// t ranges, origins on surfaces, and (special = true) NaN / infinite directions at the end.
std::vector<Ray> bench_rays(const Scene& s, uint32_t count, uint32_t seed, bool special);
std::vector<TraceMode> bench_modes();

// The brute-force reference: every triangle of every instance in double precision.
struct RefHit {
    Hit hit{};
    bool ambiguous = false;  // within tolerance of an edge, of t range ends, of another hit's t, of the 0.75 rule
    double t_tol = 0, b_tol = 0;  // single-precision tolerance of the hit's t and barycentrics
};
RefHit reference_trace(const Scene& s, const Ray& r, const TraceMode& m);
// For "accept first hit": is this (instance index, geometry, primitive) any accepted hit of the ray?
bool reference_accepts(const Scene& s, const Ray& r, const TraceMode& m, const Hit& h, bool* near_edge);

// Compare a traced hit with the reference: 0 = same, 1 = differs, 2 = differs but the ray is ambiguous.
// ulps: tolerance for t and barycentrics (relative 1e-5 by default, see the .cpp).
int compare_hit(const RefHit& ref, const Hit& got, const TraceMode& m, const Scene& s, const Ray& r, bool barycentrics = true);
std::string describe_hit(const Hit& h);

// small deterministic random generator (xorshift)
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint32_t u32() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return uint32_t(s >> 11); }
    float f01() { return (u32() >> 8) * (1.0f / 16777216.0f); }
    float range(float a, float b) { return a + (b - a) * f01(); }
};

}  // namespace xl::rt
