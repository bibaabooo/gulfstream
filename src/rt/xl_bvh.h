// xl_bvh.h: the console GPU's ray/node test (image_bvh_intersect_ray and image_bvh64_intersect_ray) as plain C++,
// and the facts of the console BVH format (version 6) the tests and the translator need.
//
// This is the reference ("C++ mirror") of the HLSL function xl_bvh_test in xl_bvh.hlsli. Both compute the same
// operations in the same order in IEEE single precision without fused multiply-add, so their results are
// bit-identical (proven by bvh_gputest.exe). What the hardware does is defined here by three sources, in order:
//   1. the console SDK's hardware page (descriptor fields, node formats, return modes, inactive lanes);
//   2. the SDK's software model of the instruction that ships in its CPU traversal header (box slab test, sort
//      network, watertight triangle test with its edge tie rule, the 16-bit box widening): our operations follow
//      it step for step, and bvh_test.exe checks bit-identity against that header compiled from the SDK folder;
//   3. assumptions, each marked ASSUMPTION below, where neither source says what happens.
// Two DEVIATIONS from the SDK's model, both against the model and toward the hardware page (src\rt\README.md):
// barycentric numerators carry the factor dz (the model's lack it), and the box test is watertight by default.
// Half infinities in box16 nodes are widened as IEEE does (the model's CPU conversion makes them finite).
// No SDK text is copied here; names and structure are ours.
//
// Inputs are what the instruction gets: a node pointer (32-bit form: one dword; 64-bit form: two), the ray extent
// (current t max), origin, direction, inverse direction, and the 128-bit BVH descriptor. Node memory is read
// through an accessor the caller gives (the translator's raw-address load; the tests' arena).
#pragma once
#include <cstdint>
#include <cstring>

namespace xl::rt {

// ---- BVH format version 6 (facts read from the SDK's traversal headers; offsets in bytes) ----
namespace fmt {
// node pointer: low 3 bits kind, the rest a 64-byte slot number (pointer >> 3) relative to the BVH base
enum : uint32_t { kTri0 = 0, kTri1 = 1, kTri2 = 2, kTri3 = 3, kBox16 = 4, kBox32 = 5, kInstance = 6, kAabb = 7 };
constexpr uint32_t kInvalid = 0xFFFFFFFFu;
// pointers stored in box nodes keep bits 29..31 zero (the traversal puts its own bits there)
constexpr uint32_t kPointerBits = 29;
// header (64 bytes)
constexpr uint32_t kHdrFlags = 0, kHdrSize64 = 4, kHdrCrc = 8, kHdrCount = 12, kHdrBounds = 16, kHdrNodes = 40,
                   kHdrPrimRemap = 44, kHdrRoot = 48, kHdrElements = 52, kHdrParents = 56, kHdrCompression = 60;
constexpr uint32_t kFlagVersionMask = 0xFFFF, kVersion = 6, kFlagBottom = 0x80000000u, kFlagCompressed = 0x10000,
                   kFlagOffline = 0x20000, kFlagUpdatable = 0x40000, kFlagCompressedGpu = 0x80000,
                   kFlagDehydrated = 0x01000000, kFlagKdopMask = 0x00F00000;
constexpr uint32_t kUnscaledExponents = 0x007F7F7F;  // compression word of a structure in plain object space
// box nodes: 4 child pointers at +0, bounds at +16 (box32: 4 x 24 bytes, 128-byte node; box16: 4 x 12 bytes)
constexpr uint32_t kBoxBounds = 16;
// leaf (triangle node as the SDK's builders use it): 4 vertices, then metadata
constexpr uint32_t kLeafGeomFlags = 48, kLeafPrim0 = 52, kLeafPrim1 = 56, kLeafRemap = 60;
constexpr uint32_t kGeomOpaque = 0x1, kGeomFlipTri1 = 0x40, kGeomQuad = 0x80;  // low byte of +48; geometry index << 8
constexpr uint32_t kPrimIgnoreLeaf = 0xFFFFFFFFu;
// instance node (128 bytes)
constexpr uint32_t kInstObjectToWorld = 0, kInstIdMask = 48, kInstContribFlags = 52, kInstRoot = 56, kInstBlas = 60,
                   kInstWorldToObject = 64, kInstIndex = 112, kInstParent = 116, kInstCompression = 120;
constexpr uint32_t kInstRootIdentityRotation = 0x80000000u, kInstRootScaledLocal = 0x40000000u;
}  // namespace fmt

// ---- the descriptor (128 bits, four dwords as the scalar registers hold them) ----
struct BvhDescriptor {
    uint32_t w[4];
    uint64_t base_bytes() const { return (uint64_t(w[0]) | (uint64_t(w[1] & 0xFF) << 32)) << 8; }  // bits 0..39, 256-byte units
    uint32_t box_grow_ulps() const { return (w[1] >> 23) & 0xFF; }                                // bits 55..62
    bool sort() const { return (w[1] >> 31) != 0; }                                              // bit 63
    uint64_t size_nodes_minus1() const { return uint64_t(w[2]) | (uint64_t(w[3] & 0x3FF) << 32); }  // bits 64..105
    uint32_t triangle_mode() const { return (w[3] >> 24) & 1; }                                   // bit 120
    // The descriptor the SDK's traversal headers build (and the title's programs carry as constants
    // 0, 0x80000000, 0xFFFFFFFF, 0x890003FF): base 0, sorting on, no bound, return mode 1, big pages, type 8.
    static BvhDescriptor traversal_default(uint64_t base = 0, bool sort = true) {
        BvhDescriptor d{};
        d.w[0] = uint32_t(base >> 8);
        d.w[1] = uint32_t((base >> 40) & 0xFF) | (sort ? 0x80000000u : 0u);
        d.w[2] = 0xFFFFFFFFu;
        d.w[3] = 0x890003FFu;
        return d;
    }
};

struct BvhRay {
    float extent;       // current t max: boxes entered beyond it miss
    float origin[3];
    float dir[3];
    float inv_dir[3];   // given by the program (the SDK's code passes 1/dir; infinities for zero components)
};

// ---- single-precision helpers with the exact semantics the HLSL side reproduces ----
namespace detail {
inline uint32_t f2u(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
inline float u2f(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
// min/max as selects: "the second operand if it compares smaller (larger), else the first". This is how the
// SDK's software model behaves for NaN (a NaN second operand is dropped, a NaN first operand is kept); a
// hardware min instruction would drop either. HLSL uses the same selects, not min()/max().
inline float smin(float a, float b) { return (b < a) ? b : a; }
inline float smax(float a, float b) { return (a < b) ? b : a; }
inline float half_to_float(uint32_t h) {  // exact widening of an IEEE half (bits 0..15)
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 0x1F) return u2f(s | 0x7F800000u | (m << 13));
    if (e == 0) {
        if (m == 0) return u2f(s);
        // subnormal half: m * 2^-24, a normal float
        int sh = 0;
        while (!(m & 0x400)) { m <<= 1; ++sh; }
        m &= 0x3FF;
        return u2f(s | (uint32_t(127 - 15 + 1 - sh) << 23) | (m << 13));
    }
    return u2f(s | ((e + 112) << 23) | (m << 13));
}
// ASSUMPTION (box growing, descriptor bits 55..62): "number of ULPs added during a ray-box test" is applied by
// moving each box face outward by that many representable steps before the slab test. The SDK's traversal
// always passes 0 and the title's programs carry 0, so nothing depends on it.
inline float step_down(float f, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t u = f2u(f);
        if ((u & 0x7FFFFFFFu) > 0x7F800000u || u == 0xFF800000u) break;  // NaN or -inf
        if (u == 0) u = 0x80000001u;                                     // +0 -> smallest negative
        else if (u & 0x80000000u) u += 1;
        else u -= 1;
        f = u2f(u);
    }
    return f;
}
inline float step_up(float f, uint32_t n) { return -step_down(-f, n); }

// One slab test. Returns the entry distance, or +inf when the box is missed.
// watertight = false: exactly the SDK's software model. Its slab distances are rounded to nearest, so a ray that
// passes exactly through the seam between two boxes (common: flat boxes of axis-aligned floors and walls) can miss
// both: bvh_test's grid check finds such cracks. The SDK's hardware page says every ray/box test of the hardware
// is watertight. watertight = true (the default, what the translator uses): each finite per-axis entry distance is
// moved down and each exit distance up by 2^-20 of its magnitude (more than the rounding of the subtraction, the
// product and a reciprocal good to a few ulps), so no box that the exact slab test would hit is missed; the cost is
// an occasional extra child near a seam. ASSUMPTION: the hardware is at least this conservative.
inline float widen(float t, float sign) {
    float a = u2f(f2u(t) & 0x7FFFFFFFu);
    if (!(a < u2f(0x7F800000u))) return t;  // infinities (and NaN) stay
    float d = a * 9.5367431640625e-07f;     // 2^-20
    return t + sign * d;
}
inline float box_entry(const float bmin[3], const float bmax[3], const BvhRay& r, bool watertight) {
    if (bmin[0] > bmax[0] || bmin[1] > bmax[1] || bmin[2] > bmax[2]) return u2f(0x7F800000u);
    float tnear = 0.0f, tfar = r.extent;
    for (int i = 0; i < 3; ++i) {
        if (r.dir[i] == 0.0f) {
            if (r.origin[i] < bmin[i] || r.origin[i] > bmax[i]) return u2f(0x7F800000u);
        } else {
            float t1 = (bmin[i] - r.origin[i]) * r.inv_dir[i];
            float t2 = (bmax[i] - r.origin[i]) * r.inv_dir[i];
            float lo = smin(t1, t2), hi = smax(t1, t2);
            if (watertight) { lo = widen(lo, -1.0f); hi = widen(hi, 1.0f); }
            tnear = smax(tnear, lo);
            tfar = smin(tfar, hi);
            if (tfar < tnear) return u2f(0x7F800000u);
        }
    }
    return tnear;
}
}  // namespace detail

// True when the hardware would leave this lane's destination registers untouched (the SDK's hardware page: a lane
// with NaN in direction, inverse direction, origin or extent, or an infinite origin component, is inactive).
// ASSUMPTION: "inactive" means exactly what the exec mask means: the four result registers keep their values.
inline bool bvh_ray_inactive(const BvhRay& r) {
    auto nan = [](float f) { return (detail::f2u(f) & 0x7FFFFFFFu) > 0x7F800000u; };
    auto inf = [](float f) { return (detail::f2u(f) & 0x7FFFFFFFu) == 0x7F800000u; };
    if (nan(r.extent)) return true;
    for (int i = 0; i < 3; ++i)
        if (nan(r.origin[i]) || inf(r.origin[i]) || nan(r.dir[i]) || nan(r.inv_dir[i])) return true;
    return false;
}

// The test of one node whose bytes are given (32 dwords readable for box32, 16 for the others).
// kind = node pointer & 7. Kinds 6 and 7 have no hardware meaning; the SDK's software model treats every kind
// above 3 that is not 4 as a 32-bit box node, and so do we (the traversal never uses these results).
inline void bvh_test_node(const uint32_t* node, uint32_t kind, bool sort, uint32_t grow, uint32_t tri_mode,
                          const BvhRay& r, uint32_t out[4], bool watertight = true) {
    using namespace detail;
    if (kind <= fmt::kTri3) {
        // vertex slots of the four triangles of a triangle node: (0 1 2) (1 3 2) (2 3 4) (2 4 0)
        static const uint8_t kVert[4][3] = {{0, 1, 2}, {1, 3, 2}, {2, 3, 4}, {2, 4, 0}};
        float v[3][3];
        for (int k = 0; k < 3; ++k)
            for (int c = 0; c < 3; ++c) v[k][c] = u2f(node[kVert[kind][k] * 3 + c]);
        uint32_t remap = node[15] >> (kind * 8);
        float o[3] = {r.origin[0], r.origin[1], r.origin[2]}, d[3] = {r.dir[0], r.dir[1], r.dir[2]};
        // the largest direction component becomes z (ties: x before y before z)
        float mx = u2f(f2u(d[0]) & 0x7FFFFFFFu), my = u2f(f2u(d[1]) & 0x7FFFFFFFu), mz = u2f(f2u(d[2]) & 0x7FFFFFFFu);
        float mmax = smax(mx, smax(my, mz));
        int ax = 0, ay = 1, az = 2;
        if (mx == mmax) { ax = 1; ay = 2; az = 0; }
        else if (my == mmax) { ax = 2; ay = 0; az = 1; }
        float dx = d[ax], dy = d[ay], dz = d[az];
        float P[3][3];  // vertex k relative to the origin, sheared: (x*dz - dx*z, y*dz - dy*z, z)
        for (int k = 0; k < 3; ++k) {
            float x = v[k][ax] - o[ax], y = v[k][ay] - o[ay], z = v[k][az] - o[az];
            float px1 = x * dz, px2 = dx * z, py1 = y * dz, py2 = dy * z;
            P[k][0] = px1 - px2;
            P[k][1] = py1 - py2;
            P[k][2] = z;
        }
        const float* A = P[0]; const float* B = P[1]; const float* C = P[2];
        float u1 = C[0] * B[1], u2 = C[1] * B[0], U = u1 - u2;
        float v1 = A[0] * C[1], v2 = A[1] * C[0], V = v1 - v2;
        float w1 = B[0] * A[1], w2 = B[1] * A[0], W = w1 - w2;
        float tn1 = U * A[2], tn2 = V * B[2], tn3 = W * C[2];
        float t_num = (tn1 + tn2) + tn3;
        float td1 = U * dz, td2 = V * dz, td3 = W * dz;
        float t_den = (td1 + td2) + td3;
        bool miss = (U < -0.0f || V < -0.0f || W < -0.0f) && (U > 0.0f || V > 0.0f || W > 0.0f);
        miss |= (f2u(t_den) & 0x7FFFFFFFu) == 0;
        miss |= t_num * u2f((f2u(t_den) & 0x80000000u) | 0x3F800000u) <= 0.0f;
        miss |= (f2u(t_num) & 0x7FFFFFFFu) > 0x7F800000u;
        // watertight tie rule for a ray exactly on an edge (an edge function of exactly zero)
        bool wind = t_den > 0.0f;
        auto tie = [&](float ay_, float by_, float cy_) {
            if ((f2u(by_) & 0x7FFFFFFFu) == 0 && (f2u(cy_) & 0x7FFFFFFFu) == 0) {
                miss |= ay_ > 0.0f;  // degenerate edge: bottom side only
            } else {
                bool below = by_ < 0.0f || ((f2u(by_) & 0x7FFFFFFFu) == 0 && cy_ > 0.0f);
                miss |= below != wind;  // right edge only
            }
        };
        if ((f2u(U) & 0x7FFFFFFFu) == 0) tie(A[1], B[1], C[1]);
        if ((f2u(V) & 0x7FFFFFFFu) == 0) tie(B[1], C[1], A[1]);
        if ((f2u(W) & 0x7FFFFFFFu) == 0) tie(C[1], A[1], B[1]);
        if (tri_mode == 0) {
            // ASSUMPTION (return mode 0, unused by the SDK's traversal and the title): t_num, t_denom as mode 1,
            // the node's last dword plus the triangle number, hit status = not missed.
            out[0] = miss ? 0x7F800000u : f2u(t_num);
            out[1] = miss ? 0x3F800000u : f2u(t_den);
            out[2] = node[15] + kind;
            out[3] = miss ? 0u : 1u;
            return;
        }
        if (miss) { out[0] = 0x7F800000u; out[1] = 0x3F800000u; out[2] = 0; out[3] = 0; return; }
        // Barycentric numerators: the edge functions times dz, i.e. exactly the three terms t_denom is the sum of,
        // so that i_num / t_denom is the barycentric the SDK's hardware page promises. DEVIATION from the SDK's
        // CPU model, which returns the bare edge functions (its barycentrics come out divided by dz: bvh_test shows
        // them off against the brute-force reference by exactly that factor). ASSUMPTION: the hardware rounds
        // these products once, like the terms of t_denom.
        float uvw[3] = {td1, td2, td3};
        float inum = uvw[(remap & 3) == 1 ? 1 : (remap & 3) == 2 ? 2 : 0];
        float jnum = uvw[((remap >> 2) & 3) == 1 ? 1 : ((remap >> 2) & 3) == 2 ? 2 : 0];
        if ((inum < 0.0f && t_den > 0.0f) || (inum > 0.0f && t_den < 0.0f)) { inum = -inum; jnum = -jnum; }
        out[0] = f2u(t_num); out[1] = f2u(t_den); out[2] = f2u(inum); out[3] = f2u(jnum);
        return;
    }
    // box node: four children
    float res[4];
    uint32_t ptr[4];
    for (int c = 0; c < 4; ++c) {
        float bmin[3], bmax[3];
        if (kind == fmt::kBox16) {
            const uint32_t* b = node + 4 + c * 3;  // 12 bytes per box: min xyz, max xyz as halves
            uint32_t h[6] = {b[0] & 0xFFFF, b[0] >> 16, b[1] & 0xFFFF, b[1] >> 16, b[2] & 0xFFFF, b[2] >> 16};
            const float kMax = u2f(0x7F7FFFFFu);
            for (int i = 0; i < 3; ++i) {
                // widened, then clamped to the finite range (infinite halves become +-FLT_MAX), as
                // min(max(x, -FLT_MAX), FLT_MAX) with the select semantics above
                bmin[i] = smin(smax(half_to_float(h[i]), -kMax), kMax);
                bmax[i] = smin(smax(half_to_float(h[3 + i]), -kMax), kMax);
            }
        } else {
            const uint32_t* b = node + 4 + c * 6;
            for (int i = 0; i < 3; ++i) { bmin[i] = u2f(b[i]); bmax[i] = u2f(b[3 + i]); }
        }
        if (grow)
            for (int i = 0; i < 3; ++i) { bmin[i] = step_down(bmin[i], grow); bmax[i] = step_up(bmax[i], grow); }
        res[c] = box_entry(bmin, bmax, r, watertight);
        ptr[c] = res[c] <= r.extent ? node[c] : fmt::kInvalid;
    }
    if (sort) {
        // five compare-exchanges: (0,2) (1,3) (0,1) (2,3) (1,2); equal distances keep their slot order
        auto cx = [&](int a, int b) {
            if (res[a] > res[b]) {
                float t = res[a]; res[a] = res[b]; res[b] = t;
                uint32_t p = ptr[a]; ptr[a] = ptr[b]; ptr[b] = p;
            }
        };
        cx(0, 2); cx(1, 3); cx(0, 1); cx(2, 3); cx(1, 2);
    }
    for (int c = 0; c < 4; ++c) out[c] = ptr[c];
}

// Node memory reader: returns a pointer to `bytes` readable bytes at a BVH address, or nullptr.
struct BvhMemory {
    const void* (*at)(void* ctx, uint64_t address, uint32_t bytes);
    void* ctx;
};

// The whole instruction. node_ptr: the 32-bit form's dword, or the 64-bit form's two dwords as one value.
// Returns false when the lane is inactive (out untouched). Address = descriptor base + (node_ptr >> 3) * 64.
// ASSUMPTION (bounds, descriptor bits 64..105): a node slot above "size" is not read and the test reports a
// miss (box: four invalid pointers; triangle: the miss result). The SDK's traversal passes an unbounded size.
// ASSUMPTION (unreadable memory): reported as the same miss; counted by the caller.
inline bool bvh_test(const BvhDescriptor& desc, uint64_t node_ptr, const BvhRay& r, const BvhMemory& mem, uint32_t out[4],
                     bool watertight = true) {
    if (bvh_ray_inactive(r)) return false;
    uint32_t kind = uint32_t(node_ptr) & 7;
    uint64_t slot = node_ptr >> 3;
    const uint32_t* node = nullptr;
    uint64_t bound = desc.size_nodes_minus1();
    if (slot <= bound) node = static_cast<const uint32_t*>(mem.at(mem.ctx, desc.base_bytes() + slot * 64, (kind == fmt::kBox16 || kind <= 3) ? 64 : 128));
    if (!node) {
        if (kind <= 3) { out[0] = 0x7F800000u; out[1] = 0x3F800000u; out[2] = 0; out[3] = 0; }
        else out[0] = out[1] = out[2] = out[3] = fmt::kInvalid;
        return true;
    }
    bvh_test_node(node, kind, desc.sort(), desc.box_grow_ulps(), desc.triangle_mode(), r, out, watertight);
    return true;
}

}  // namespace xl::rt
