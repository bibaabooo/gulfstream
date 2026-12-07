// Rollout step 0 timing fixture (src\shader\README.md 11.9 "Timing fixture" (1)): the cost of one barrier + exchange
// round. A loop of c_d rounds over NV live values per thread (NV statements per round), groups of T threads (T a
// multiple of 64), with SITE = 1 one value slot per round in the hybrid's emitted form (publish, XL_SYNC, group-word
// exit, collect of the next lane's value) and with SITE = 0 the same loop without it (exit on the thread's own
// counter, the exchange replaced by a local term). (t_site - t_plain) / t_plain * NV = the site's cost in statements.
#ifndef T
#define T 64
#endif
#ifndef NV
#define NV 200
#endif
#ifndef SITE
#define SITE 1
#endif
#define W 64u
#define K (T / 64)
#define RS "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), UAV(u0), UAV(u1), UAV(u2)"

cbuffer C : register(b0) { uint c_rounds; uint c_groups; uint c_salt; uint c_unused; };
StructuredBuffer<uint> in_x : register(t0);
RWStructuredBuffer<uint> out_v : register(u0);

#if SITE
groupshared uint xl_xv[2 * K * W];
groupshared uint xl_xa[2];
#define XL_V(g, l) xl_xv[(((g) & 1u) * K + xl_w) * W + (l)]
#define XL_SYNC { GroupMemoryBarrierWithGroupSync(); xl_g++; }
#endif

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint gi : SV_GroupIndex, uint3 gid3 : SV_GroupID) {
    const uint xl_w = gi / W, xl_lane = gi % W;
    const uint id = gid3.x * T + gi;
    uint r[NV];
    [unroll] for (uint k = 0u; k < NV; k++) r[k] = in_x[(id * 7u + k) & 0xffffu] ^ (k * 0x9E3779B9u) ^ c_salt;
    const uint n = c_rounds;
#if SITE
    uint xl_g = 0u;
    if (gi == 0u) { xl_xa[0] = 0u; xl_xa[1] = 0u; }
    XL_SYNC
    uint i = 0u;
    bool inside = n != 0u;
    [loop] for (;;) {
        if (inside) {
            [unroll] for (uint k = 0u; k < NV; k++) r[k] = r[k] * 1664525u + r[(k + 1u) % NV];
            XL_V(xl_g, xl_lane) = r[0];
        }
        if (xl_lane == 0u && inside) xl_xa[xl_g & 1u] = xl_g;
        XL_SYNC
        if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;
        if (inside) {
            r[1] += XL_V(xl_g - 1u, (xl_lane + 1u) & (W - 1u));
            i++;
            inside = i < n;
        }
    }
#else
    [loop] for (uint i = 0u; i < n; i++) {
        [unroll] for (uint k = 0u; k < NV; k++) r[k] = r[k] * 1664525u + r[(k + 1u) % NV];
        r[1] += r[0] ^ xl_lane;
    }
#endif
    uint acc = 0u;
    [unroll] for (uint k2 = 0u; k2 < NV; k2++) acc = acc * 31u + r[k2];
    out_v[id] = acc;
}
