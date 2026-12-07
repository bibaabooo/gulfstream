// xl_bvh.hlsli: the console GPU's ray/node test (image_bvh_intersect_ray, image_bvh64_intersect_ray) as an HLSL
// function for translated shaders. Bit-identical to the C++ mirror in xl_bvh.h (proven by bvh_gputest.exe on the
// host GPU); see xl_bvh.h for where the definition comes from and every assumption.
//
// The includer provides node memory by GPU address of the title (the translator's raw-address load):
//     uint4 XL_BVH_LOAD4(uint2 address)     // address = (low dword, high dword), 16-byte aligned
//
// The instruction becomes, with the instruction's operands:
//     dst = xl_bvh_test(descriptor, uint2(node_ptr, 0) or the 64-bit pointer's (low, high),
//                       ray_extent, origin, direction, inverse_direction, dst);
// The last argument is the destination's old value: an inactive lane (NaN in the ray, infinite origin) keeps it,
// as the hardware leaves the registers of such a lane alone (assumption, see xl_bvh.h). The A16 form passes the
// direction and its inverse as halves: widen them with f16tof32 first.
//
// Exactness: every float operation below is single precision, without contraction (precise), in the order of the
// C++ mirror; min/max are selects with the mirror's NaN behaviour, not min()/max(). Compile with -denorm preserve
// (SM 6.2+) for the mirror's default; with -denorm ftz the results equal the mirror run with flush-to-zero (both
// checked by rt_gputest).
#ifndef XL_BVH_HLSLI
#define XL_BVH_HLSLI

#ifndef XL_BVH_WATERTIGHT
#define XL_BVH_WATERTIGHT 1  // 0: the SDK software model's box test (cracks at box seams), for comparisons only
#endif

static const uint XL_BVH_INVALID = 0xFFFFFFFFu;
static const uint XL_BVH_BOX16 = 4u;

float xl_bvh_smin(float a, float b) { return (b < a) ? b : a; }
float xl_bvh_smax(float a, float b) { return (a < b) ? b : a; }
bool xl_bvh_isnan(float f) { return (asuint(f) & 0x7FFFFFFFu) > 0x7F800000u; }
bool xl_bvh_isinf(float f) { return (asuint(f) & 0x7FFFFFFFu) == 0x7F800000u; }

bool xl_bvh_ray_inactive(float extent, float3 o, float3 d, float3 inv) {
    if (xl_bvh_isnan(extent)) return true;
    [unroll] for (uint i = 0; i < 3; ++i)
        if (xl_bvh_isnan(o[i]) || xl_bvh_isinf(o[i]) || xl_bvh_isnan(d[i]) || xl_bvh_isnan(inv[i])) return true;
    return false;
}

// box growing: each face moved outward by n representable steps (assumption, see xl_bvh.h; 0 in practice)
float xl_bvh_step_down(float f, uint n) {
    for (uint i = 0; i < n; ++i) {
        uint u = asuint(f);
        if ((u & 0x7FFFFFFFu) > 0x7F800000u || u == 0xFF800000u) break;
        if (u == 0u) u = 0x80000001u;
        else if (u & 0x80000000u) u += 1u;
        else u -= 1u;
        f = asfloat(u);
    }
    return f;
}
float xl_bvh_step_up(float f, uint n) { return -xl_bvh_step_down(-f, n); }

float xl_bvh_widen(float t, float s) {
    precise float a = asfloat(asuint(t) & 0x7FFFFFFFu);
    if (!(a < asfloat(0x7F800000u))) return t;
    precise float d = a * 9.5367431640625e-07f;  // 2^-20
    precise float sd = s * d;
    precise float r = t + sd;
    return r;
}

float xl_bvh_box_entry(float3 bmin, float3 bmax, float extent, float3 o, float3 d, float3 inv) {
    if (bmin.x > bmax.x || bmin.y > bmax.y || bmin.z > bmax.z) return asfloat(0x7F800000u);
    precise float tnear = 0.0f;
    precise float tfar = extent;
    [unroll] for (uint i = 0; i < 3; ++i) {
        if (d[i] == 0.0f) {
            if (o[i] < bmin[i] || o[i] > bmax[i]) return asfloat(0x7F800000u);
        } else {
            precise float s1 = bmin[i] - o[i];
            precise float s2 = bmax[i] - o[i];
            precise float t1 = s1 * inv[i];
            precise float t2 = s2 * inv[i];
            precise float lo = xl_bvh_smin(t1, t2);
            precise float hi = xl_bvh_smax(t1, t2);
            if (XL_BVH_WATERTIGHT) { lo = xl_bvh_widen(lo, -1.0f); hi = xl_bvh_widen(hi, 1.0f); }
            tnear = xl_bvh_smax(tnear, lo);
            tfar = xl_bvh_smin(tfar, hi);
            if (tfar < tnear) return asfloat(0x7F800000u);
        }
    }
    return tnear;
}

uint2 xl_bvh_add64(uint2 a, uint2 b) {
    uint lo = a.x + b.x;
    return uint2(lo, a.y + b.y + (lo < a.x ? 1u : 0u));
}

// The test of one node at `addr` (64-byte aligned) of kind `kind` (node pointer & 7).
uint4 xl_bvh_test_node(uint2 addr, uint kind, bool sort, uint grow, uint tri_mode, float extent, float3 o, float3 d, float3 inv) {
    uint4 q0 = XL_BVH_LOAD4(addr);
    uint4 q1 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(16, 0)));
    uint4 q2 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(32, 0)));
    uint4 q3 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(48, 0)));
    if (kind <= 3u) {
        // the five vertices of a triangle node, and its triangles (0 1 2) (1 3 2) (2 3 4) (2 4 0); chosen by
        // selects, not by indexing (an indexed array would live in scratch memory)
        float3 V0 = asfloat(q0.xyz), V1 = asfloat(uint3(q0.w, q1.xy)), V2 = asfloat(uint3(q1.zw, q2.x));
        float3 V3 = asfloat(q2.yzw), V4 = asfloat(q3.xyz);
        float3 v0 = kind == 0u ? V0 : kind == 1u ? V1 : V2;
        float3 v1 = kind == 0u ? V1 : kind == 1u ? V3 : kind == 2u ? V3 : V4;
        float3 v2 = kind == 0u ? V2 : kind == 1u ? V2 : kind == 2u ? V4 : V0;
        uint word15 = q3.w;
        uint remap = word15 >> (kind * 8u);
        float mx = asfloat(asuint(d.x) & 0x7FFFFFFFu), my = asfloat(asuint(d.y) & 0x7FFFFFFFu), mz = asfloat(asuint(d.z) & 0x7FFFFFFFu);
        float mmax = xl_bvh_smax(mx, xl_bvh_smax(my, mz));
        // the largest direction component becomes z (ties: x before y before z)
        float3 oo = o, dd = d;
        if (mx == mmax) { oo = o.yzx; dd = d.yzx; v0 = v0.yzx; v1 = v1.yzx; v2 = v2.yzx; }
        else if (my == mmax) { oo = o.zxy; dd = d.zxy; v0 = v0.zxy; v1 = v1.zxy; v2 = v2.zxy; }
        precise float ax = v0.x - oo.x, ay = v0.y - oo.y, az = v0.z - oo.z;
        precise float bx = v1.x - oo.x, by = v1.y - oo.y, bz = v1.z - oo.z;
        precise float cx = v2.x - oo.x, cy = v2.y - oo.y, cz = v2.z - oo.z;
        precise float a1 = ax * dd.z, a2 = dd.x * az, a3 = ay * dd.z, a4 = dd.y * az;
        precise float b1 = bx * dd.z, b2 = dd.x * bz, b3 = by * dd.z, b4 = dd.y * bz;
        precise float c1 = cx * dd.z, c2 = dd.x * cz, c3 = cy * dd.z, c4 = dd.y * cz;
        precise float Ax = a1 - a2, Ay = a3 - a4, Bx = b1 - b2, By = b3 - b4, Cx = c1 - c2, Cy = c3 - c4;
        precise float u1 = Cx * By, u2 = Cy * Bx, U = u1 - u2;
        precise float w1v = Ax * Cy, w2v = Ay * Cx, V = w1v - w2v;
        precise float w1 = Bx * Ay, w2 = By * Ax, W = w1 - w2;
        precise float tn1 = U * az, tn2 = V * bz, tn3 = W * cz;
        precise float tn12 = tn1 + tn2;
        precise float t_num = tn12 + tn3;
        precise float td1 = U * dd.z, td2 = V * dd.z, td3 = W * dd.z;
        precise float td12 = td1 + td2;
        precise float t_den = td12 + td3;
        bool miss = (U < -0.0f || V < -0.0f || W < -0.0f) && (U > 0.0f || V > 0.0f || W > 0.0f);
        miss = miss || ((asuint(t_den) & 0x7FFFFFFFu) == 0u);
        precise float sgn = asfloat((asuint(t_den) & 0x80000000u) | 0x3F800000u);
        precise float tsg = t_num * sgn;
        miss = miss || (tsg <= 0.0f);
        miss = miss || xl_bvh_isnan(t_num);
        bool wind = t_den > 0.0f;
        // watertight tie rule for a ray exactly on an edge
        [unroll] for (uint e = 0; e < 3; ++e) {
            float edge = e == 0u ? U : e == 1u ? V : W;
            float py = e == 0u ? Ay : e == 1u ? By : Cy;
            float qy = e == 0u ? By : e == 1u ? Cy : Ay;
            float ry = e == 0u ? Cy : e == 1u ? Ay : By;
            if ((asuint(edge) & 0x7FFFFFFFu) == 0u) {
                if ((asuint(qy) & 0x7FFFFFFFu) == 0u && (asuint(ry) & 0x7FFFFFFFu) == 0u) {
                    miss = miss || (py > 0.0f);
                } else {
                    bool below = qy < 0.0f || ((asuint(qy) & 0x7FFFFFFFu) == 0u && ry > 0.0f);
                    miss = miss || (below != wind);
                }
            }
        }
        if (tri_mode == 0u)
            return uint4(miss ? 0x7F800000u : asuint(t_num), miss ? 0x3F800000u : asuint(t_den), word15 + kind, miss ? 0u : 1u);
        if (miss) return uint4(0x7F800000u, 0x3F800000u, 0u, 0u);
        uint ri = remap & 3u, rj = (remap >> 2) & 3u;
        precise float inum = ri == 1u ? td2 : ri == 2u ? td3 : td1;
        precise float jnum = rj == 1u ? td2 : rj == 2u ? td3 : td1;
        if ((inum < 0.0f && t_den > 0.0f) || (inum > 0.0f && t_den < 0.0f)) {
            inum = asfloat(asuint(inum) ^ 0x80000000u);
            jnum = asfloat(asuint(jnum) ^ 0x80000000u);
        }
        return uint4(asuint(t_num), asuint(t_den), asuint(inum), asuint(jnum));
    }
    // box node: child pointers in q0, bounds from +16 (box32: 96 bytes, box16: 48 bytes)
    uint n[28];
    n[0] = q0.x; n[1] = q0.y; n[2] = q0.z; n[3] = q0.w; n[4] = q1.x; n[5] = q1.y; n[6] = q1.z; n[7] = q1.w;
    n[8] = q2.x; n[9] = q2.y; n[10] = q2.z; n[11] = q2.w; n[12] = q3.x; n[13] = q3.y; n[14] = q3.z; n[15] = q3.w;
    [unroll] for (uint z = 16; z < 28; ++z) n[z] = 0u;
    if (kind != XL_BVH_BOX16) {
        uint4 q4 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(64, 0)));
        uint4 q5 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(80, 0)));
        uint4 q6 = XL_BVH_LOAD4(xl_bvh_add64(addr, uint2(96, 0)));
        n[16] = q4.x; n[17] = q4.y; n[18] = q4.z; n[19] = q4.w; n[20] = q5.x; n[21] = q5.y; n[22] = q5.z; n[23] = q5.w;
        n[24] = q6.x; n[25] = q6.y; n[26] = q6.z; n[27] = q6.w;
    }
    float res[4];
    uint ptr[4];
    const float kMax = asfloat(0x7F7FFFFFu);
    [unroll] for (uint c = 0; c < 4; ++c) {
        float3 bmin, bmax;
        if (kind == XL_BVH_BOX16) {
            uint w0 = n[4 + c * 3], w1b = n[5 + c * 3], w2b = n[6 + c * 3];
            float3 lo = f16tof32(uint3(w0, w0 >> 16, w1b));
            float3 hi = f16tof32(uint3(w1b >> 16, w2b, w2b >> 16));
            bmin = float3(xl_bvh_smin(xl_bvh_smax(lo.x, -kMax), kMax), xl_bvh_smin(xl_bvh_smax(lo.y, -kMax), kMax),
                          xl_bvh_smin(xl_bvh_smax(lo.z, -kMax), kMax));
            bmax = float3(xl_bvh_smin(xl_bvh_smax(hi.x, -kMax), kMax), xl_bvh_smin(xl_bvh_smax(hi.y, -kMax), kMax),
                          xl_bvh_smin(xl_bvh_smax(hi.z, -kMax), kMax));
        } else {
            bmin = asfloat(uint3(n[4 + c * 6], n[5 + c * 6], n[6 + c * 6]));
            bmax = asfloat(uint3(n[7 + c * 6], n[8 + c * 6], n[9 + c * 6]));
        }
        if (grow != 0u) {
            bmin = float3(xl_bvh_step_down(bmin.x, grow), xl_bvh_step_down(bmin.y, grow), xl_bvh_step_down(bmin.z, grow));
            bmax = float3(xl_bvh_step_up(bmax.x, grow), xl_bvh_step_up(bmax.y, grow), xl_bvh_step_up(bmax.z, grow));
        }
        res[c] = xl_bvh_box_entry(bmin, bmax, extent, o, d, inv);
        ptr[c] = res[c] <= extent ? n[c] : XL_BVH_INVALID;
    }
    if (sort) {
        // compare-exchanges (0,2) (1,3) (0,1) (2,3) (1,2); equal distances keep their slot order
        [unroll] for (uint k = 0; k < 5; ++k) {
            uint a = k == 0u ? 0u : k == 1u ? 1u : k == 2u ? 0u : k == 3u ? 2u : 1u;
            uint b = k == 0u ? 2u : k == 1u ? 3u : k == 2u ? 1u : k == 3u ? 3u : 2u;
            if (res[a] > res[b]) {
                float t = res[a]; res[a] = res[b]; res[b] = t;
                uint p = ptr[a]; ptr[a] = ptr[b]; ptr[b] = p;
            }
        }
    }
    return uint4(ptr[0], ptr[1], ptr[2], ptr[3]);
}

// The instruction. desc: the four descriptor dwords; node_ptr: (pointer, 0) for the 32-bit form, (low, high) for
// the 64-bit form; prev: the destination's value before the instruction.
uint4 xl_bvh_test(uint4 desc, uint2 node_ptr, float extent, float3 o, float3 d, float3 inv, uint4 prev) {
    if (xl_bvh_ray_inactive(extent, o, d, inv)) return prev;
    uint kind = node_ptr.x & 7u;
    uint2 slot = uint2((node_ptr.x >> 3) | (node_ptr.y << 29), node_ptr.y >> 3);
    uint2 bound = uint2(desc.z, desc.w & 0x3FFu);
    bool inside = slot.y < bound.y || (slot.y == bound.y && slot.x <= bound.x);
    if (!inside) return kind <= 3u ? uint4(0x7F800000u, 0x3F800000u, 0u, 0u) : uint4(XL_BVH_INVALID, XL_BVH_INVALID, XL_BVH_INVALID, XL_BVH_INVALID);
    uint2 base = uint2(desc.x << 8, (desc.x >> 24) | ((desc.y & 0xFFu) << 8));
    uint2 off = uint2(slot.x << 6, (slot.y << 6) | (slot.x >> 26));
    uint2 addr = xl_bvh_add64(base, off);
    bool sort = (desc.y >> 31) != 0u;
    uint grow = (desc.y >> 23) & 0xFFu;
    uint tri_mode = (desc.w >> 24) & 1u;
    return xl_bvh_test_node(addr, kind, sort, grow, tri_mode, extent, o, d, inv);
}

#endif  // XL_BVH_HLSLI
