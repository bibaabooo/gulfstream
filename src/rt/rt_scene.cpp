// rt_scene.cpp: bench scenes, ray sets and the brute-force reference (see rt_scene.h).
#include "rt_scene.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace xl::rt {
namespace {

void identity(float m[12]) {
    static const float id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    std::memcpy(m, id, sizeof id);
}

// object-to-world from rotation (axis, angle), scale and translation
void make_xform(float m[12], const float axis_in[3], float angle, const float scale[3], const float t[3]) {
    double ax[3] = {axis_in[0], axis_in[1], axis_in[2]};
    double l = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    if (l < 1e-9) { ax[0] = 0; ax[1] = 0; ax[2] = 1; l = 1; }
    for (double& c : ax) c /= l;
    double c = std::cos(angle), s = std::sin(angle), C = 1 - c;
    double R[3][3] = {
        {c + ax[0] * ax[0] * C, ax[0] * ax[1] * C - ax[2] * s, ax[0] * ax[2] * C + ax[1] * s},
        {ax[1] * ax[0] * C + ax[2] * s, c + ax[1] * ax[1] * C, ax[1] * ax[2] * C - ax[0] * s},
        {ax[2] * ax[0] * C - ax[1] * s, ax[2] * ax[1] * C + ax[0] * s, c + ax[2] * ax[2] * C}};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) m[r * 4 + k] = float(R[r][k] * scale[k]);
        m[r * 4 + 3] = t[r];
    }
}

void add_tri(Geometry& g, const float a[3], const float b[3], const float c[3]) {
    uint32_t base = uint32_t(g.v.size() / 3);
    for (const float* p : {a, b, c}) g.v.insert(g.v.end(), p, p + 3);
    g.idx.insert(g.idx.end(), {base, base + 1, base + 2});
}

Geometry cube(bool opaque, bool idx16, int face_lo = 0, int face_hi = 6) {
    Geometry g;
    g.opaque = opaque;
    g.idx16 = idx16;
    for (int i = 0; i < 8; ++i) g.v.insert(g.v.end(), {float(i & 1) - 0.5f, float((i >> 1) & 1) - 0.5f, float((i >> 2) & 1) - 0.5f});
    // faces with outward winding as seen from outside, alternating windings are not wanted here
    const uint32_t f[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    for (int i = face_lo; i < face_hi; ++i) {
        g.idx.insert(g.idx.end(), {f[i][0], f[i][1], f[i][2]});
        g.idx.insert(g.idx.end(), {f[i][0], f[i][2], f[i][3]});
    }
    return g;
}

Geometry grid(int n, float step, bool opaque, bool idx16) {
    Geometry g;
    g.opaque = opaque;
    g.idx16 = idx16;
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x) g.v.insert(g.v.end(), {(x - n / 2) * step, (y - n / 2) * step, 0.0f});
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            uint32_t a = y * (n + 1) + x, b = a + 1, c = a + (n + 1), d = c + 1;
            // alternate the diagonal so that both quad pairings appear
            if ((x + y) & 1) { g.idx.insert(g.idx.end(), {a, b, d}); g.idx.insert(g.idx.end(), {a, d, c}); }
            else { g.idx.insert(g.idx.end(), {a, b, c}); g.idx.insert(g.idx.end(), {c, b, d}); }
        }
    return g;
}

Geometry sphere(int seg, int rings, float r, bool opaque, bool idx16) {
    Geometry g;
    g.opaque = opaque;
    g.idx16 = idx16;
    const double pi = 3.14159265358979323846;
    for (int j = 0; j <= rings; ++j)
        for (int i = 0; i <= seg; ++i) {
            double th = pi * j / rings, ph = 2 * pi * i / seg;
            g.v.insert(g.v.end(), {float(r * std::sin(th) * std::cos(ph)), float(r * std::cos(th)), float(r * std::sin(th) * std::sin(ph))});
        }
    for (int j = 0; j < rings; ++j)
        for (int i = 0; i < seg; ++i) {
            uint32_t a = j * (seg + 1) + i, b = a + 1, c = a + seg + 1, d = c + 1;
            if (j != 0) g.idx.insert(g.idx.end(), {a, c, b});
            if (j != rings - 1) g.idx.insert(g.idx.end(), {b, c, d});
        }
    return g;
}

Geometry fan(int n, float r, bool opaque) {
    Geometry g;
    g.opaque = opaque;
    g.v.insert(g.v.end(), {0, 0, 0});
    for (int i = 0; i <= n; ++i) {
        double a = 2 * 3.14159265358979323846 * i / n;
        g.v.insert(g.v.end(), {float(r * std::cos(a)), float(r * std::sin(a)), 0.25f * float(i & 1)});
    }
    for (int i = 0; i < n; ++i) g.idx.insert(g.idx.end(), {0u, uint32_t(1 + i), uint32_t(2 + i)});
    return g;
}

void bounds_of(Scene& s) {
    for (int k = 0; k < 3; ++k) { s.lo[k] = 1e30f; s.hi[k] = -1e30f; }
    for (const Instance& in : s.instances)
        for (const Geometry& g : s.blases[in.blas].geoms)
            for (size_t i = 0; i < g.v.size(); i += 3)
                for (int r = 0; r < 3; ++r) {
                    float w = in.m[r * 4] * g.v[i] + in.m[r * 4 + 1] * g.v[i + 1] + in.m[r * 4 + 2] * g.v[i + 2] + in.m[r * 4 + 3];
                    if (w < s.lo[r]) s.lo[r] = w;
                    if (w > s.hi[r]) s.hi[r] = w;
                }
}

Instance inst(uint32_t blas, uint32_t id) {
    Instance i;
    identity(i.m);
    i.blas = blas;
    i.id = id;
    return i;
}

}  // namespace

std::vector<Scene> bench_scenes() {
    std::vector<Scene> out;
    {   // 1. random triangles: two geometries (opaque, non-opaque), both windings, one instance
        Scene s;
        s.name = "tris";
        Rng rng(11);
        Blas b;
        for (int gi = 0; gi < 2; ++gi) {
            Geometry g;
            g.opaque = gi == 0;
            for (int i = 0; i < 150; ++i) {
                float c[3] = {rng.range(-10, 10), rng.range(-10, 10), rng.range(-10, 10)};
                float sz = rng.range(0.2f, 4.0f);
                float p[3][3];
                for (auto& v : p)
                    for (int k = 0; k < 3; ++k) v[k] = c[k] + rng.range(-sz, sz);
                add_tri(g, p[0], p[1], p[2]);
            }
            b.geoms.push_back(g);
        }
        s.blases.push_back(b);
        s.instances.push_back(inst(0, 7));
        bounds_of(s);
        out.push_back(s);
    }
    {   // 2. instanced boxes: rotation, scale (also mirrored), masks, instance flags, 16-bit indices
        Scene s;
        s.name = "boxes";
        Blas b0, b1;
        b0.geoms.push_back(cube(true, true));
        b1.geoms.push_back(cube(false, true, 0, 3));
        b1.geoms.push_back(cube(true, false, 3, 6));
        s.blases = {b0, b1};
        Rng rng(22);
        const uint32_t masks[] = {1, 2, 4, 0x80, 0xFF};
        const uint32_t flags[] = {0, kInstCullDisable, kInstFrontCCW, kInstForceOpaque, kInstForceNonOpaque, kInstFrontCCW | kInstCullDisable};
        for (int i = 0; i < 48; ++i) {
            Instance in = inst(i % 3 == 2 ? 1 : 0, (rng.u32() & 0xFFFFFF));
            float axis[3] = {rng.range(-1, 1), rng.range(-1, 1), rng.range(-1, 1)};
            float sc[3] = {rng.range(0.3f, 2.5f), rng.range(0.3f, 2.5f), rng.range(0.3f, 2.5f)};
            if (i % 7 == 3) sc[1] = -sc[1];  // mirrored instance
            if (i % 5 == 0) sc[1] = sc[2] = sc[0];
            float t[3] = {rng.range(-15, 15), rng.range(-15, 15), rng.range(-15, 15)};
            make_xform(in.m, axis, rng.range(0, 6.28f), sc, t);
            if (i % 11 == 0) { float z[3] = {0, 0, 1}; float one[3] = {1, 1, 1}; make_xform(in.m, z, 0, one, t); }  // pure translation
            in.mask = masks[i % 5];
            in.flags = flags[i % 6];
            in.contrib = i * 3;
            s.instances.push_back(in);
        }
        bounds_of(s);
        out.push_back(s);
    }
    {   // 3. grid: shared vertices and edges on exact coordinates (watertightness), a vertical copy
        Scene s;
        s.name = "grid";
        Blas b;
        b.geoms.push_back(grid(32, 0.5f, true, false));
        s.blases.push_back(b);
        s.instances.push_back(inst(0, 1));
        Instance v = inst(0, 2);
        const float m[12] = {1, 0, 0, 0, 0, 0, -1, 3, 0, 1, 0, 0};  // rotated 90 degrees about x, moved up
        std::memcpy(v.m, m, sizeof m);
        s.instances.push_back(v);
        bounds_of(s);
        out.push_back(s);
    }
    {   // 4. edge cases: zero-area triangles, slivers, coplanar overlaps (t ties), huge and tiny scales
        Scene s;
        s.name = "edges";
        Blas b;
        Geometry g;
        const float z0[3] = {0, 0, 0}, x1[3] = {1, 0, 0}, x2[3] = {2, 0, 0}, y1[3] = {0, 1, 0};
        add_tri(g, z0, x1, x2);           // collinear
        add_tri(g, z0, z0, y1);           // repeated vertex
        const float s0[3] = {-2, 0, 1}, s1[3] = {2, 0, 1}, s2[3] = {0, 1e-4f, 1};
        add_tri(g, s0, s1, s2);           // sliver
        const float c0[3] = {-1, -1, 2}, c1[3] = {1, -1, 2}, c2[3] = {0, 1, 2};
        add_tri(g, c0, c1, c2);           // coplanar pair, same plane z = 2
        const float d0[3] = {-1, 1, 2}, d1[3] = {1, 1, 2}, d2[3] = {0, -1, 2};
        add_tri(g, d0, d2, d1);
        const float h0[3] = {-1e4f, -1e4f, -5}, h1[3] = {1e4f, -1e4f, -5}, h2[3] = {0, 1e4f, -5};
        add_tri(g, h0, h1, h2);           // huge
        const float t0[3] = {3, 3, 3}, t1[3] = {3.0001f, 3, 3}, t2[3] = {3, 3.0001f, 3};
        add_tri(g, t0, t1, t2);           // tiny
        b.geoms.push_back(g);
        b.geoms.push_back(fan(12, 1.5f, false));
        s.blases.push_back(b);
        s.instances.push_back(inst(0, 100));
        Instance big = inst(0, 101), small = inst(0, 102);
        const float mb[12] = {20, 0, 0, 5, 0, 20, 0, 0, 0, 0, 20, 0};
        const float ms[12] = {0.02f, 0, 0, -3, 0, 0.02f, 0, 0, 0, 0, 0.02f, 0};
        std::memcpy(big.m, mb, sizeof mb);
        std::memcpy(small.m, ms, sizeof ms);
        big.mask = 2;
        s.instances.push_back(big);
        s.instances.push_back(small);
        bounds_of(s);
        // keep ray generation near the interesting region, not the huge triangle
        for (int k = 0; k < 3; ++k) { s.lo[k] = -6; s.hi[k] = 6; }
        out.push_back(s);
    }
    {   // 5. mixed: a bottom level of three geometries (sphere idx16, fan non-opaque, small grid) and boxes
        Scene s;
        s.name = "mixed";
        Blas b0, b1;
        b0.geoms.push_back(sphere(16, 10, 1.0f, true, true));
        b0.geoms.push_back(fan(16, 1.8f, false));
        b0.geoms.push_back(grid(6, 0.4f, true, true));
        b1.geoms.push_back(cube(true, false));
        s.blases = {b0, b1};
        Rng rng(55);
        for (int i = 0; i < 20; ++i) {
            Instance in = inst(i & 1, 1000 + i);
            float axis[3] = {rng.range(-1, 1), rng.range(-1, 1), rng.range(-1, 1)};
            float sc[3] = {rng.range(0.5f, 2.0f), rng.range(0.5f, 2.0f), rng.range(0.5f, 2.0f)};
            float t[3] = {rng.range(-12, 12), rng.range(-12, 12), rng.range(-12, 12)};
            make_xform(in.m, axis, rng.range(0, 6.28f), sc, t);
            in.mask = (i % 4 == 0) ? 0x10 : 0xFF;
            s.instances.push_back(in);
        }
        bounds_of(s);
        out.push_back(s);
    }
    return out;
}

std::vector<TraceMode> bench_modes() {
    return {
        {0, 0xFF, false, "closest"},
        {0, 0xFF, true, "anyhit"},
        {kRayCullBack, 0xFF, false, "cull-back"},
        {kRayCullFront, 0xFF, true, "cull-front+anyhit"},
        {kRayCullOpaque, 0xFF, true, "cull-opaque+anyhit"},
        {kRayCullNonOpaque, 0xFF, false, "cull-nonopaque"},
        {kRayForceOpaque, 0xFF, true, "force-opaque"},
        {kRayForceNonOpaque, 0xFF, true, "force-nonopaque+anyhit"},
        {kRayAcceptFirst, 0xFF, false, "accept-first"},
        {kRayAcceptFirst | kRayCullBack, 0xFF, true, "accept-first+cull-back+anyhit"},
        {0, 0x01, false, "mask-01"},
        {0, 0x86, true, "mask-86+anyhit"},
    };
}

// ---- rays ----
namespace {
struct WorldTri { double p[3][3]; };
void world_tri(const Scene& s, const Instance& in, const Geometry& g, size_t t, double out[3][3]) {
    for (int k = 0; k < 3; ++k) {
        const float* v = &g.v[g.idx[t * 3 + k] * 3];
        for (int r = 0; r < 3; ++r)
            out[k][r] = double(in.m[r * 4]) * v[0] + double(in.m[r * 4 + 1]) * v[1] + double(in.m[r * 4 + 2]) * v[2] + in.m[r * 4 + 3];
    }
}
}  // namespace

std::vector<Ray> bench_rays(const Scene& s, uint32_t count, uint32_t seed, bool special) {
    Rng rng(seed * 7919 + uint32_t(s.name.size()) * 131 + uint32_t(s.name[0]));
    std::vector<Ray> rays;
    rays.reserve(count + 16);
    float ext[3], lo[3], hi[3];
    for (int k = 0; k < 3; ++k) {
        ext[k] = (s.hi[k] - s.lo[k]) * 0.25f + 1.0f;
        lo[k] = s.lo[k] - ext[k];
        hi[k] = s.hi[k] + ext[k];
    }
    auto pick_tri = [&](double p[3][3]) {
        const Instance& in = s.instances[rng.u32() % s.instances.size()];
        const Blas& b = s.blases[in.blas];
        const Geometry& g = b.geoms[rng.u32() % b.geoms.size()];
        world_tri(s, in, g, rng.u32() % (g.idx.size() / 3), p);
    };
    const float inf = std::numeric_limits<float>::infinity();
    for (uint32_t i = 0; i < count; ++i) {
        Ray r{};
        for (int k = 0; k < 3; ++k) r.o[k] = rng.range(lo[k], hi[k]);
        r.tmin = 0.0f;
        r.tmax = 1e30f;
        uint32_t kind = rng.u32() % 100;
        double target[3];
        bool aimed = false;
        if (kind < 35) {
            float d[3] = {rng.range(-1, 1), rng.range(-1, 1), rng.range(-1, 1)};
            std::memcpy(r.d, d, sizeof d);
        } else if (kind < 60) {  // aimed at a random point inside a triangle
            double p[3][3];
            pick_tri(p);
            double a = rng.f01(), b = rng.f01();
            if (a + b > 1) { a = 1 - a; b = 1 - b; }
            for (int k = 0; k < 3; ++k) target[k] = p[0][k] + a * (p[1][k] - p[0][k]) + b * (p[2][k] - p[0][k]);
            aimed = true;
        } else if (kind < 70) {  // aimed exactly at a vertex
            double p[3][3];
            pick_tri(p);
            for (int k = 0; k < 3; ++k) target[k] = p[rng.u32() % 3][k];
            aimed = true;
        } else if (kind < 80) {  // aimed at a point on an edge (midpoint or random point)
            double p[3][3];
            pick_tri(p);
            int e = rng.u32() % 3;
            double a = (rng.u32() & 1) ? 0.5 : rng.f01();
            for (int k = 0; k < 3; ++k) target[k] = p[e][k] + a * (p[(e + 1) % 3][k] - p[e][k]);
            aimed = true;
        } else if (kind < 88) {  // axis-aligned direction (zero components: infinite reciprocals)
            int ax = rng.u32() % 3;
            r.d[0] = r.d[1] = r.d[2] = 0.0f;
            r.d[ax] = (rng.u32() & 1) ? 1.0f : -1.0f;
            if (rng.u32() & 1) r.d[ax] *= rng.range(0.1f, 10.0f);
        } else if (kind < 93) {  // parallel to the plane z = 0 (the grid), or to a coordinate plane
            r.d[0] = rng.range(-1, 1);
            r.d[1] = rng.range(-1, 1);
            r.d[2] = 0.0f;
            if (rng.u32() & 1) r.o[2] = 0.0f;  // inside the plane
        } else {  // t ranges
            float d[3] = {rng.range(-1, 1), rng.range(-1, 1), rng.range(-1, 1)};
            std::memcpy(r.d, d, sizeof d);
            switch (rng.u32() % 4) {
                case 0: r.tmin = rng.range(0, 20); break;
                case 1: r.tmax = rng.range(0, 10); break;
                case 2: r.tmin = r.tmax = rng.range(0, 20); break;
                default: r.tmax = inf; break;
            }
        }
        if (aimed) {
            for (int k = 0; k < 3; ++k) r.d[k] = float(target[k] - r.o[k]);
            if (rng.u32() % 4 == 0) {  // shorten the range to end near the target
                r.tmax = (rng.u32() & 1) ? 1.0f : 0.9999f;
            }
        }
        if (r.d[0] == 0 && r.d[1] == 0 && r.d[2] == 0) r.d[2] = 1;
        rays.push_back(r);
    }
    if (special) {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        Ray base{{0, 0, 0}, 0, {0, 0, 1}, 1e30f};
        Ray r = base; r.d[0] = nan; rays.push_back(r);
        r = base; r.d[1] = inf; rays.push_back(r);
        r = base; r.o[2] = inf; rays.push_back(r);
        r = base; r.o[0] = nan; rays.push_back(r);
        r = base; r.d[2] = 0; rays.push_back(r);  // zero direction
        r = base; r.tmax = nan; rays.push_back(r);
        r = base; r.tmin = 5; r.tmax = 1; rays.push_back(r);  // empty range
    }
    return rays;
}

// ---- brute force ----
namespace {

struct Cand {
    double t, u, v;
    bool front, opaque;
    bool uncertain;  // near an edge, a range end or the any-hit rule boundary
    uint32_t inst, geom, prim;
    double t_tol = 0, b_tol = 0;  // what single precision can be expected to get right for this triangle
    bool degenerate = false;      // a zero-area triangle near the ray: never the answer, makes the ray ambiguous
};

bool finite3(const float* a) { return std::isfinite(a[0]) && std::isfinite(a[1]) && std::isfinite(a[2]); }

// inverse of a 3x4 affine matrix in double
bool invert(const float m[12], double w[12]) {
    double a[3][3], t[3];
    for (int r = 0; r < 3; ++r) { for (int k = 0; k < 3; ++k) a[r][k] = m[r * 4 + k]; t[r] = m[r * 4 + 3]; }
    double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                 a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (det == 0) return false;
    double inv[3][3] = {
        {(a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det, (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det, (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det},
        {(a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det, (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det, (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det},
        {(a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det, (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det, (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det}};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) w[r * 4 + k] = inv[r][k];
        w[r * 4 + 3] = -(inv[r][0] * t[0] + inv[r][1] * t[1] + inv[r][2] * t[2]);
    }
    return true;
}

bool accept_rule(uint32_t prim, uint32_t id, double u, double v, bool bary) { return ((prim ^ id) & 1) == 0 && (!bary || u + v < 0.75); }

// every candidate of the ray that survives masks, culling and opacity culling, inside [tmin - eps, tmax + eps]
void candidates(const Scene& s, const Ray& r, const TraceMode& m, std::vector<Cand>& out) {
    out.clear();
    for (uint32_t ii = 0; ii < s.instances.size(); ++ii) {
        const Instance& in = s.instances[ii];
        if ((in.mask & m.mask) == 0) continue;
        double w[12];
        if (!invert(in.m, w)) continue;
        double o[3], d[3];
        for (int k = 0; k < 3; ++k) {
            o[k] = w[k * 4] * r.o[0] + w[k * 4 + 1] * r.o[1] + w[k * 4 + 2] * r.o[2] + w[k * 4 + 3];
            d[k] = w[k * 4] * r.d[0] + w[k * 4 + 1] * r.d[1] + w[k * 4 + 2] * r.d[2];
        }
        const Blas& b = s.blases[in.blas];
        for (uint32_t gi = 0; gi < b.geoms.size(); ++gi) {
            const Geometry& g = b.geoms[gi];
            bool opaque = g.opaque;
            if (in.flags & kInstForceOpaque) opaque = true;
            if (in.flags & kInstForceNonOpaque) opaque = false;
            if (m.flags & kRayForceOpaque) opaque = true;
            if (m.flags & kRayForceNonOpaque) opaque = false;
            if ((m.flags & kRayCullOpaque) && opaque) continue;
            if ((m.flags & kRayCullNonOpaque) && !opaque) continue;
            for (uint32_t t = 0; t < g.idx.size() / 3; ++t) {
                const float* p0 = &g.v[g.idx[t * 3] * 3];
                const float* p1 = &g.v[g.idx[t * 3 + 1] * 3];
                const float* p2 = &g.v[g.idx[t * 3 + 2] * 3];
                double e1[3], e2[3], tv[3];
                for (int k = 0; k < 3; ++k) { e1[k] = double(p1[k]) - p0[k]; e2[k] = double(p2[k]) - p0[k]; tv[k] = o[k] - p0[k]; }
                double pv[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
                double det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
                double n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                double nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                double dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (dl == 0) continue;
                if (nl == 0) {
                    // zero-area triangle: DXR never reports it, but the instruction's division-free test can report a
                    // grazing "hit" on a collinear triangle when rounding makes t_denom non-zero (the SDK's model
                    // does). A ray whose line passes near one is ambiguous.
                    double ctr[3], rad = 0, cx[3], cd = 0;
                    for (int k = 0; k < 3; ++k) ctr[k] = (double(p0[k]) + p1[k] + p2[k]) / 3;
                    for (const float* pv3 : {p0, p1, p2}) {
                        double rr = 0;
                        for (int k = 0; k < 3; ++k) rr += (pv3[k] - ctr[k]) * (pv3[k] - ctr[k]);
                        rad = std::fmax(rad, std::sqrt(rr));
                    }
                    double w3[3] = {ctr[0] - o[0], ctr[1] - o[1], ctr[2] - o[2]};
                    cx[0] = w3[1] * d[2] - w3[2] * d[1]; cx[1] = w3[2] * d[0] - w3[0] * d[2]; cx[2] = w3[0] * d[1] - w3[1] * d[0];
                    for (double q : cx) cd += q * q;
                    if (std::sqrt(cd) / dl <= rad * 1.01 + 1e-6) {
                        // the earliest t at which the ray comes near the segment
                        Cand c{(w3[0] * d[0] + w3[1] * d[1] + w3[2] * d[2]) / (dl * dl) - 1.01 * rad / dl, 0, 0, false, true, true, ii, gi, t};
                        c.degenerate = true;
                        out.push_back(c);
                    }
                    continue;
                }
                double cosang = std::fabs(det) / (nl * dl);
                if (det == 0) continue;
                double inv = 1.0 / det;
                double u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
                double q[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
                double v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
                double tt = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
                // edge distance in barycentric units, made relative to the triangle's conditioning
                // single precision limits: coordinates carry about 2^-24 of their magnitude, so a triangle that is
                // small against its distance from the origin has a wide uncertain band, and the instruction's
                // division-free t (products of coordinates relative to the ray origin) loses about eps * R / |d|
                double scale = std::fmax(std::fabs(o[0]), std::fmax(std::fabs(o[1]), std::fabs(o[2]))), R = 0;
                for (const float* pv3 : {p0, p1, p2}) {
                    double rr = 0;
                    for (int k = 0; k < 3; ++k) { scale = std::fmax(scale, std::fabs(double(pv3[k]))); rr += (pv3[k] - o[k]) * (pv3[k] - o[k]); }
                    R = std::fmax(R, std::sqrt(rr));
                }
                // the object-space ray itself carries the rounding of the world-to-object transform
                double wn = 0, wo = std::fmax(std::fabs(double(r.o[0])), std::fmax(std::fabs(double(r.o[1])), std::fabs(double(r.o[2]))));
                for (int q = 0; q < 3; ++q) wn = std::fmax(wn, std::fabs(w[q * 4]) + std::fabs(w[q * 4 + 1]) + std::fabs(w[q * 4 + 2]));
                scale = std::fmax(scale, wo * wn);
                const double abs_eps = 1e-6 * scale;
                double longest = 0;
                for (int e = 0; e < 3; ++e) {
                    const float* a3 = e == 0 ? p0 : e == 1 ? p1 : p2;
                    const float* b3 = e == 0 ? p1 : e == 1 ? p2 : p0;
                    double ll = 0;
                    for (int k = 0; k < 3; ++k) ll += (double(b3[k]) - a3[k]) * (double(b3[k]) - a3[k]);
                    longest = std::fmax(longest, std::sqrt(ll));
                }
                const double altitude = nl / longest;  // the smallest height of the triangle
                // the edge functions are products of coordinates relative to the ray origin: their cancellation grows
                // with (distance / triangle size)^2
                const double far = R / longest;
                const double eb = std::fmax(std::fmax(2e-5 / std::fmin(1.0, cosang * 50 + 1e-3), 4 * abs_eps / altitude), 8e-7 * far * far);
                double wb = 1 - u - v;
                double mb = std::fmin(u, std::fmin(v, wb));
                if (mb < -eb) continue;
                double te = std::fmax(1e-5 * std::fmax(1.0, std::fabs(tt)) / std::fmin(1.0, cosang * 50 + 1e-3), 4e-6 * R / dl);
                te = std::fmax(te, 4 * abs_eps / (dl * std::fmax(cosang, 1e-12)));  // grazing rays: position error / slope
                double tmin = r.tmin, tmax = r.tmax;
                if (tt < tmin - te || tt > tmax + te) continue;
                if (tt <= 0 && tmin <= 0 && tt < -te) continue;
                // DXR: front face = clockwise as seen from the ray origin in object space (left-handed), i.e. the
                // geometric normal (v1-v0) x (v2-v0) points against the ray. Agrees with the SDK's traversal (front
                // when its t_denom is positive) and with host DXR (bvh_gputest).
                bool front = (n[0] * d[0] + n[1] * d[1] + n[2] * d[2]) < 0;
                if (in.flags & kInstFrontCCW) front = !front;
                bool cull_off = (in.flags & kInstCullDisable) != 0;
                if (!cull_off && (m.flags & kRayCullBack) && !front) continue;
                if (!cull_off && (m.flags & kRayCullFront) && front) continue;
                Cand c{tt, u, v, front, opaque, false, ii, gi, t};
                c.t_tol = te;
                c.b_tol = eb;
                c.uncertain = mb < eb || std::fabs(tt - tmin) <= te || std::fabs(tt - tmax) <= te || tt < tmin || tt > tmax ||
                              cosang < 1e-6;
                if (!opaque && m.anyhit && m.bary_rule && ((t ^ in.id) & 1) == 0 && std::fabs(u + v - 0.75) < 1e-4) c.uncertain = true;
                out.push_back(c);
            }
        }
    }
}

bool accepted(const Cand& c, const Scene& s, const TraceMode& m) {
    if (c.opaque || !m.anyhit) return true;
    return accept_rule(c.prim, s.instances[c.inst].id, c.u, c.v, m.bary_rule);
}

Hit to_hit(const Cand& c, const Scene& s) {
    Hit h{};
    h.status = 1;
    h.t = float(c.t);
    h.inst_index = c.inst;
    h.inst_id = s.instances[c.inst].id;
    h.geom = c.geom;
    h.prim = c.prim;
    h.bary[0] = float(c.u);
    h.bary[1] = float(c.v);
    h.front = c.front ? 1 : 0;
    return h;
}

}  // namespace

RefHit reference_trace(const Scene& s, const Ray& r, const TraceMode& m) {
    RefHit ref;
    if (!finite3(r.o) || !finite3(r.d) || std::isnan(r.tmin) || std::isnan(r.tmax)) { ref.ambiguous = true; return ref; }
    thread_local std::vector<Cand> cs;
    candidates(s, r, m, cs);
    // closest accepted certain-or-uncertain candidate; ambiguity when an uncertain one could change the answer
    const Cand* best = nullptr;
    for (const Cand& c : cs) {
        if (c.degenerate || c.t < r.tmin || c.t > r.tmax) continue;
        if (!accepted(c, s, m)) continue;
        if (!best || c.t < best->t) best = &c;
    }
    if (best) { ref.hit = to_hit(*best, s); ref.t_tol = best->t_tol; ref.b_tol = best->b_tol; }
    double tb = best ? best->t : 1e300;
    double tie = 1e-5 * std::fmax(1.0, std::fabs(tb));
    for (const Cand& c : cs) {
        if (&c == best) { if (c.uncertain) ref.ambiguous = true; continue; }
        bool acc = accepted(c, s, m);
        if (c.uncertain && c.t <= tb + tie) ref.ambiguous = true;          // might have been the closest
        if (acc && best && std::fabs(c.t - tb) <= tie) ref.ambiguous = true;  // t tie: traversal order decides
        if (!acc && c.uncertain) ref.ambiguous = true;
    }
    if ((m.flags & kRayAcceptFirst) && !cs.empty()) {
        for (const Cand& c : cs) if (c.uncertain) ref.ambiguous = true;
    }
    return ref;
}

bool reference_accepts(const Scene& s, const Ray& r, const TraceMode& m, const Hit& h, bool* near_edge) {
    thread_local std::vector<Cand> cs;
    candidates(s, r, m, cs);
    for (const Cand& c : cs)
        if (c.inst == h.inst_index && c.geom == h.geom && c.prim == h.prim && accepted(c, s, m)) {
            if (near_edge) *near_edge = c.uncertain;
            return true;
        }
    return false;
}

int compare_hit(const RefHit& ref, const Hit& got, const TraceMode& m, const Scene& s, const Ray& r, bool barycentrics) {
    const Hit& e = ref.hit;
    bool same = true;
    if ((m.flags & kRayAcceptFirst) != 0) {
        // any accepted hit is right; the status must match the existence of one
        if (e.status != got.status) same = false;
        else if (got.status) {
            bool edge = false;
            same = reference_accepts(s, r, m, got, &edge);
        }
    } else if (e.status != got.status) {
        same = false;
    } else if (e.status) {
        auto close = [](float a, float b, float rel) { return std::fabs(double(a) - b) <= rel * std::fmax(1.0, std::fabs(double(b))); };
        same = e.inst_index == got.inst_index && e.inst_id == got.inst_id && e.geom == got.geom && e.prim == got.prim &&
               e.front == got.front && (close(got.t, e.t, 2e-4f) || std::fabs(double(got.t) - e.t) <= 2 * ref.t_tol) &&
               (!barycentrics || ((close(got.bary[0], e.bary[0], 2e-3f) || std::fabs(double(got.bary[0]) - e.bary[0]) <= 2 * ref.b_tol) &&
                                  (close(got.bary[1], e.bary[1], 2e-3f) || std::fabs(double(got.bary[1]) - e.bary[1]) <= 2 * ref.b_tol)));
    }
    if (same) return 0;
    return ref.ambiguous ? 2 : 1;
}

std::string describe_hit(const Hit& h) {
    char b[256];
    if (!h.status) return "miss";
    std::snprintf(b, sizeof b, "hit t=%.7g inst=%u(id %u) geom=%u prim=%u bary=(%.6g,%.6g) %s", h.t, h.inst_index, h.inst_id, h.geom,
                  h.prim, h.bary[0], h.bary[1], h.front ? "front" : "back");
    return b;
}

}  // namespace xl::rt
