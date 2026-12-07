// rt_cases.h: random node-test cases (synthetic nodes of every kind with edge-case rays), shared by bvh_test.exe
// (mirror vs the SDK's model) and bvh_gputest.exe (HLSL vs mirror).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "rt_scene.h"
#include "xl_bvh.h"

namespace xl::rt {

// ---- synthetic nodes ----
inline float rnd_coord(Rng& r) {
    switch (r.u32() % 16) {
        case 0: return 0.0f;
        case 1: return -0.0f;
        case 2: return float(int(r.u32() % 9) - 4);         // small integers: exact edges and vertices
        case 3: return float(int(r.u32() % 9) - 4) * 0.5f;
        case 4: return r.range(-1e-3f, 1e-3f);
        case 5: return r.range(-1e5f, 1e5f);
        case 6: return detail::u2f(r.u32() & 0x807FFFFFu);         // subnormal
        default: return r.range(-8, 8);
    }
}
inline uint16_t rnd_half(Rng& r) {
    switch (r.u32() % 12) {
        case 0: return 0x7C00;  // +inf
        case 1: return 0xFC00;  // -inf
        case 2: return uint16_t(0x7E00 | (r.u32() & 0x1FF));  // NaN
        case 3: return uint16_t(r.u32() & 0x83FF);            // subnormal
        case 4: return 0x7BFF;  // max
        default: {
            // a random finite value of moderate size
            uint32_t e = 8 + r.u32() % 14;
            return uint16_t((r.u32() & 0x8000) | (e << 10) | (r.u32() & 0x3FF));
        }
    }
}
inline void make_node(Rng& r, uint32_t kind, uint32_t node[32]) {
    for (int i = 0; i < 32; ++i) node[i] = r.u32();
    if (kind <= 3) {
        float V[5][3];
        for (auto& v : V)
            for (float& c : v) c = rnd_coord(r);
        if (r.u32() % 4 == 0) std::memcpy(V[1], V[0], 12);         // degenerate
        if (r.u32() % 8 == 0) for (int k = 0; k < 3; ++k) V[2][k] = 0.5f * (V[0][k] + V[1][k]);  // collinear
        if (r.u32() % 16 == 0) V[r.u32() % 5][r.u32() % 3] = std::numeric_limits<float>::infinity();
        if (r.u32() % 32 == 0) V[r.u32() % 5][r.u32() % 3] = std::numeric_limits<float>::quiet_NaN();
        for (int v = 0; v < 5; ++v)
            for (int k = 0; k < 3; ++k) node[v * 3 + k] = detail::f2u(V[v][k]);
        // remap: valid indices mostly, sometimes the unused value 3
        uint32_t remap = 0;
        for (int t = 0; t < 4; ++t) {
            uint32_t I = r.u32() % 3, J = (I + 1 + r.u32() % 2) % 3;
            if (r.u32() % 16 == 0) I = 3;
            remap |= (I | (J << 2) | ((r.u32() & 0xF) << 4)) << (8 * t);
        }
        node[15] = remap;
        return;
    }
    for (int c = 0; c < 4; ++c) node[c] = (r.u32() % 8 == 0) ? 0xFFFFFFFFu : (r.u32() & 0x1FFFFFFF);
    if (kind == fmt::kBox16) {
        for (int c = 0; c < 4; ++c) {
            uint16_t h[6];
            for (int i = 0; i < 6; ++i) h[i] = rnd_half(r);
            if (r.u32() % 3) for (int i = 0; i < 3; ++i) if (detail::half_to_float(h[i]) > detail::half_to_float(h[3 + i])) std::swap(h[i], h[3 + i]);
            node[4 + c * 3] = h[0] | (h[1] << 16);
            node[5 + c * 3] = h[2] | (h[3] << 16);
            node[6 + c * 3] = h[4] | (h[5] << 16);
        }
        return;
    }
    for (int c = 0; c < 4; ++c) {
        float lo[3], hi[3];
        for (int k = 0; k < 3; ++k) {
            lo[k] = rnd_coord(r);
            hi[k] = rnd_coord(r);
            if (r.u32() % 4 && lo[k] > hi[k]) std::swap(lo[k], hi[k]);
            if (r.u32() % 10 == 0) hi[k] = lo[k];  // flat box
        }
        if (r.u32() % 20 == 0) lo[r.u32() % 3] = -std::numeric_limits<float>::infinity();
        if (r.u32() % 40 == 0) hi[r.u32() % 3] = std::numeric_limits<float>::quiet_NaN();
        for (int k = 0; k < 3; ++k) { node[4 + c * 6 + k] = detail::f2u(lo[k]); node[7 + c * 6 + k] = detail::f2u(hi[k]); }
    }
}
inline BvhRay make_ray(Rng& r, const uint32_t* node, uint32_t kind) {
    BvhRay ray{};
    for (int k = 0; k < 3; ++k) ray.origin[k] = rnd_coord(r);
    uint32_t how = r.u32() % 8;
    if (kind <= 3 && how < 4) {
        // aimed at a vertex, an edge point or the inside of one of the node's triangles
        static const int kV[4][3] = {{0, 1, 2}, {1, 3, 2}, {2, 3, 4}, {2, 4, 0}};
        float P[3][3];
        for (int v = 0; v < 3; ++v)
            for (int k = 0; k < 3; ++k) P[v][k] = detail::u2f(node[kV[kind][v] * 3 + k]);
        float a = (how == 0) ? 0.0f : (how == 1) ? 0.5f : r.f01(), b = (how == 0 || how == 1) ? 0.0f : r.f01() * (1 - a);
        for (int k = 0; k < 3; ++k) ray.dir[k] = (P[0][k] + a * (P[1][k] - P[0][k]) + b * (P[2][k] - P[0][k])) - ray.origin[k];
    } else {
        for (int k = 0; k < 3; ++k) ray.dir[k] = (r.u32() % 5 == 0) ? 0.0f : rnd_coord(r);
    }
    for (int k = 0; k < 3; ++k) ray.inv_dir[k] = 1.0f / ray.dir[k];
    if (r.u32() % 16 == 0) ray.inv_dir[r.u32() % 3] *= 1.0001f;  // the program's reciprocal need not be exact
    switch (r.u32() % 8) {
        case 0: ray.extent = std::numeric_limits<float>::infinity(); break;
        case 1: ray.extent = 0.0f; break;
        case 2: ray.extent = r.range(0, 0.5f); break;
        default: ray.extent = r.range(0, 100); break;
    }
    if (r.u32() % 64 == 0) ray.dir[r.u32() % 3] = std::numeric_limits<float>::quiet_NaN();  // inactive lane
    if (r.u32() % 64 == 0) ray.origin[r.u32() % 3] = std::numeric_limits<float>::infinity();
    return ray;
}

}  // namespace xl::rt
