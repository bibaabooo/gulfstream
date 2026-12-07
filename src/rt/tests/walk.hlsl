// walk.hlsl: the exact path on the host GPU. A plain traversal of the CONSOLE structures (format version 6:
// SDK-built bottom levels, our top level) that calls xl_bvh_test for every node, with the console traversal's
// semantics (instance mask, ray into the bottom level's local space, instance and ray flags, culling by the sign of
// t_denom, t range against tmin and the committed t, the bench's any-hit stand-in, accept-first). Same algorithm as
// walk_trace in rt_walk.cpp; its reciprocals are the GPU's (1/x is not exact in DXIL), so hits may differ from the
// CPU walk in the last bits of t. It measures what L1 (translated node tests) costs per ray on this GPU.
#define RS "DescriptorTable(SRV(t0)), DescriptorTable(SRV(t1)), DescriptorTable(UAV(u0)), RootConstants(num32BitConstants=8, b0)"
struct RayIn { float3 o; float tmin; float3 d; float tmax; };
struct HitOut { uint status; float t; uint instanceId; uint instanceIndex; uint prim; uint geom; float2 bary; uint front; uint pad0; uint pad1; uint pad2; };
ByteAddressBuffer Arena : register(t0);
StructuredBuffer<RayIn> Rays : register(t1);
RWStructuredBuffer<HitOut> Hits : register(u0);
cbuffer C : register(b0) { uint g_flags; uint g_mask; uint g_anyhit; uint g_bary_rule; uint g_count; uint g_tlas_lo; uint g_tlas_hi; uint g_pad; };

// title memory: the arena lies at 0x40_0000_0000 and is smaller than 4 GiB, so the low dword is the offset
uint4 XL_BVH_LOAD4(uint2 a) { return Arena.Load4(a.x); }
uint ld(uint2 a, uint off) { return Arena.Load(a.x + off); }
#include "xl_bvh.hlsli"

uint2 node_va(uint2 bvh, uint ptr) { return xl_bvh_add64(bvh, uint2((ptr >> 3) << 6, ptr >> 29)); }

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_count) return;
    RayIn r = Rays[tid.x];
    HitOut hit = (HitOut)0;
    const uint4 desc = uint4(0u, 0x80000000u, 0xFFFFFFFFu, 0x890003FFu);  // base 0, sorted, unbounded, mode 1
    const uint2 tlas = uint2(g_tlas_lo, g_tlas_hi);
    uint2 stack[96];  // (node pointer, instance node pointer or ~0 for the top level)
    int sp = 0;
    float tcur = r.tmax;
    uint root = ld(tlas, 48);
    if (root != 0xFFFFFFFFu) { stack[0] = uint2(root, 0xFFFFFFFFu); sp = 1; }
    float3 o = r.o, d = r.d, inv = 1.0f / r.d;
    uint cur_inst = 0xFFFFFFFEu, inst_flags = 0u;
    uint2 cur_bvh = tlas;
    [loop] while (sp > 0) {
        --sp;
        uint2 e = stack[sp];
        if (e.y == 0xFFFFFFFFu) {
            if (cur_inst != 0xFFFFFFFFu) { o = r.o; d = r.d; inv = 1.0f / r.d; cur_inst = 0xFFFFFFFFu; cur_bvh = tlas; }
        } else if (e.y != cur_inst) {
            uint2 iv = node_va(tlas, e.y);
            cur_bvh = uint2(ld(iv, 60) << 8, ld(iv, 60) >> 24);
            cur_inst = e.y;
            uint packed = ld(iv, 56);
            float W[12];
            [unroll] for (uint k = 0; k < 12; ++k) W[k] = asfloat(ld(iv, 64 + 4 * k));
            o = r.o; d = r.d;
            if (!(packed & 0x80000000u)) {
                precise float3 oo, dd;
                [unroll] for (uint q = 0; q < 3; ++q) {
                    precise float a1 = W[3 + 3 * q] * r.o.x, a2 = W[4 + 3 * q] * r.o.y, a3 = W[5 + 3 * q] * r.o.z;
                    precise float b1 = W[3 + 3 * q] * r.d.x, b2 = W[4 + 3 * q] * r.d.y, b3 = W[5 + 3 * q] * r.d.z;
                    precise float a12 = a1 + a2, b12 = b1 + b2;
                    oo[q] = a12 + a3;
                    dd[q] = b12 + b3;
                }
                o = oo; d = dd;
            }
            precise float3 ot = o + float3(W[0], W[1], W[2]);
            o = ot;
            inv = 1.0f / d;
            inst_flags = ld(iv, 52) >> 24;
        }
        uint kind = e.x & 7u;
        if (kind == 6u) {
            uint2 iv = node_va(cur_bvh, e.x);
            if (((ld(iv, 48) >> 24) & g_mask) == 0u) continue;
            uint broot = ld(iv, 56) & 0x3FFFFFFFu;
            if (broot == 0x3FFFFFFFu) continue;
            stack[sp++] = uint2(broot, e.x);
            continue;
        }
        // 64-bit node pointer of the node: (bvh >> 6 << 3) + pointer
        uint2 b3 = uint2((cur_bvh.x >> 3) | (cur_bvh.y << 29), cur_bvh.y >> 3);
        uint2 p64 = xl_bvh_add64(b3, uint2(e.x, 0u));
        uint4 res = xl_bvh_test(desc, p64, tcur, o, d, inv, uint4(0x7F800000u, 0x3F800000u, 0u, 0u));
        if (xl_bvh_ray_inactive(tcur, o, d, inv)) { hit = (HitOut)0; break; }
        if (kind == 4u || kind == 5u) {
            [unroll] for (int c = 3; c >= 0; --c)
                if (res[c] != 0xFFFFFFFFu && sp < 95) stack[sp++] = uint2(res[c], e.y);
            continue;
        }
        uint2 lv = node_va(cur_bvh, e.x);
        uint gf = ld(lv, 48);
        if (kind == 0u && (gf & 0x80u) != 0u) stack[sp++] = uint2(e.x | 1u, e.y);
        uint prim = ld(lv, kind == 0u ? 52u : 56u);
        if (prim == 0xFFFFFFFFu) continue;
        uint rforce = g_flags & 3u;
        uint iforce = (inst_flags >> 2) & 3u;
        uint force = rforce != 0u ? rforce : iforce;
        bool opaque = (force | (gf & 1u)) == 1u;
        if ((g_flags & (opaque ? 0x40u : 0x80u)) != 0u) continue;
        float tden = asfloat(res.y);
        float rcp = 1.0f / tden;
        precise float t = asfloat(res.x) * rcp;
        bool front = (rcp > 0.0f) != ((inst_flags & 2u) != 0u);
        if ((inst_flags & 1u) == 0u) {
            if ((g_flags & 0x10u) != 0u && !front) continue;
            if ((g_flags & 0x20u) != 0u && front) continue;
        }
        if (t < r.tmin || t >= tcur) continue;
        precise float b0 = asfloat(res.z) * rcp, b1 = asfloat(res.w) * rcp;
        uint2 iv = node_va(tlas, e.y);
        uint id = ld(iv, 48) & 0xFFFFFFu;
        if (!opaque && g_anyhit != 0u && !(((prim ^ id) & 1u) == 0u && (g_bary_rule == 0u || b0 + b1 < 0.75f))) continue;
        tcur = t;
        hit.status = 1u;
        hit.t = t;
        hit.instanceId = id;
        hit.instanceIndex = ld(iv, 112);
        hit.geom = gf >> 8;
        hit.prim = prim;
        hit.bary = float2(b0, b1);
        hit.front = front ? 1u : 0u;
        if ((g_flags & 4u) != 0u) break;
    }
    Hits[tid.x] = hit;
}
