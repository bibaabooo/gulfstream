// Rollout step 0 of the hybrid model (src\shader\README.md 11.10): one console program, written by hand in three
// host shapes, plus the probe of the host's wave layout. Compiled at run time by hybrid_step0.exe with the defines:
//   T      real threads of the console group (W = 64 console lanes per wave, K = ceil(T / 64) console waves)
//   MODEL  0 probe of host waves (numthreads PT), 1 barrier hybrid (11.1-11.4: one host thread per console lane,
//          exchange area in group memory), 2 wave model (one host thread per console wave, lanes in series),
//          3 split wave (one 32-lane host wave per console wave, two console lanes per host thread)
//   MUT    a mutation that must make the comparison fail (negative controls, see MUT_* below)
//
// The console program (what the C++ reference in step0.cpp executes, wave by wave, lanes in lock step):
//   0x00 ENTRY  exec = flat < T; v = entry(flat); if exec: v ^= in_x[flat]; s_n = in_n[wave]; s_acc = seed
//               s_n == 0: branch EXIT                                            (per-wave, data-dependent trip count)
//   0x10 H      exec: v = lcg(v, s_i); s_r = v_readlane(v, s_i * 7 & 63)         (one-writer slot; may read a ghost lane)
//               v_cmpx: exec2 = exec & ((v >> 3) & 3) != 0; s_cbranch_execz J    ("any" slot)
//   0x20 R      v = v ^ (DPP row_shr:1 fi:0 bound_ctrl:1 of v) + s_r; s_acc += 1  (value slot + ballot of EXEC)
//   0x30 J      exec restored; vcc = exec & (v & 0x80); {s_lo, s_hi} = vcc        (ballot as a 64-bit number)
//               s_acc = mix(s_acc, s_lo, s_hi, s_r); exec: v += s_acc + mbcnt(s_lo, s_hi)
//               s_i++; s_i < s_n: branch H                                        (loop [H, E) = [0x10, 0x40))
//   0x40 EXIT   every lane's v (ghost lanes too: registers at s_endpgm), the wave's scalars
#ifndef T
#define T 64
#endif
#ifndef MODEL
#define MODEL 1
#endif
#ifndef MUT
#define MUT 0
#endif
#define W 64u
#define K ((T + 63) / 64)
#define TPAD (K * 64)

// negative controls (each must FAIL the comparison; 1 and 8 may hang and run only where a hang is harmless)
#define MUT_IFSYNC 1     // (a) one XL_SYNC under a lane-dependent if
#define MUT_SLOT 2       // (b) the DPP collector reads slot src + 1
#define MUT_GEN 3        // (c) one XL_SYNC does not bump the generation
#define MUT_EXTRA 4      // (d) a wave that falls out of the loop takes one more round
#define MUT_NOCLEAR 5    // the ballot accumulator is never cleared
#define MUT_WAVE0 6      // all waves of the group share wave 0's slots
#define MUT_PARITY 7     // the value slots have one copy instead of two (a race: may pass by luck)
#define MUT_BREAKOWN 8   // a g-loop left on the wave's own condition (the foxhound bug)
#define MUT_SPLITMAP 9   // split wave: v_readlane maps console lane L to host lane L / 2, slot L & 1 (wrong)

#define RS "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), UAV(u0), UAV(u1), UAV(u2)"

cbuffer C : register(b0) { uint c_d; uint c_groups; uint c_salt; uint c_unused; };
StructuredBuffer<uint> in_x : register(t0);
StructuredBuffer<uint> in_n : register(t1);
RWStructuredBuffer<uint> out_v : register(u0);   // [group][TPAD] every lane's v at the end
RWStructuredBuffer<uint> out_s : register(u1);   // [group][K][8] the wave's scalars
RWStructuredBuffer<uint> out_g : register(u2);   // [group][TPAD] hybrid: final xl_g; split wave: layout flags

uint lcg(uint v, uint i) { return v * 1664525u + 1013904223u + i; }
uint rotl5(uint x) { return (x << 5) | (x >> 27); }
uint below(uint l) { return (1u << l) - 1u; }  // l < 32
uint mbcnt64(uint lo, uint hi, uint l) { return l < 32u ? countbits(lo & below(l)) : countbits(lo) + countbits(hi & below(l - 32u)); }
uint mix(uint acc, uint lo, uint hi, uint r) { return (acc ^ lo) + rotl5(hi) + countbits(lo) + countbits(hi) + r; }
uint entry_v(uint gg, uint flat) { return (gg * TPAD + flat) * 0x9E3779B9u ^ c_salt; }
void store_scalars(uint gw, uint acc, uint i, uint lo, uint hi, uint r, uint n) {
    uint o = gw * 8u;
    out_s[o + 0u] = acc; out_s[o + 1u] = i; out_s[o + 2u] = lo; out_s[o + 3u] = hi; out_s[o + 4u] = r; out_s[o + 5u] = n;
}

#if MODEL == 0
// ---- probe: do numthreads(PT) groups form host waves of threads 32k .. 32k + 31, in order, and stay converged? ----
#ifndef PT
#define PT 64
#endif
[RootSignature(RS)]
[WaveSize(32)]
[numthreads(PT, 1, 1)]
void main(uint gi : SV_GroupIndex, uint3 gid3 : SV_GroupID) {
    uint f = 0u;
    if (WaveGetLaneCount() != 32u) f |= 1u;
    if (WaveGetLaneIndex() != gi % 32u) f |= 2u;
    if (WaveReadLaneFirst(gi) != (gi & ~31u)) f |= 4u;
    if (WaveActiveMin(gi) != (gi & ~31u) || WaveActiveMax(gi) != (gi | 31u)) f |= 8u;
    if (WaveActiveCountBits(true) != 32u) f |= 16u;
    // a lane-divergent branch on data, then a wave-uniform loop whose trip count is data: converged again after it?
    uint x = in_x[gid3.x * PT + gi];
    if (x & 1u) x = x * 3u + 1u; else x ^= 0x55u;
    uint n = in_n[gid3.x] & 15u, acc = 0u;
    for (uint i = 0u; i < n; i++) {
        if (WaveActiveCountBits(true) != 32u) f |= 32u;
        acc += WaveReadLaneAt(x, (gi + i) & 31u);
    }
    if (WaveActiveCountBits(true) != 32u) f |= 64u;
    out_g[gid3.x * PT + gi] = f;
    out_v[gid3.x * PT + gi] = acc;
}

#elif MODEL == 1
// ---- barrier hybrid, exactly the emitted form of README 11.2 / 11.4 ----
groupshared uint xl_xv[2 * K * W];   // value slots      [g & 1][wave][lane]
groupshared uint xl_xm[3 * K * 2];   // mask accumulator [g % 3][wave][lo, hi]
groupshared uint xl_xs[2 * K * 4];   // wave scalars     [g & 1][wave][0: "any" tag, 1..3: one-writer words]
groupshared uint xl_xa[2];           // group word       [g & 1]: "a wave is still inside this loop"
#if MUT == MUT_WAVE0
#define XL_WV 0u
#else
#define XL_WV xl_w
#endif
#if MUT == MUT_PARITY
#define XL_V(g, l) xl_xv[XL_WV * W + (l)]
#else
#define XL_V(g, l) xl_xv[(((g) & 1u) * K + XL_WV) * W + (l)]
#endif
#define XL_M(g, h) xl_xm[(((g) % 3u) * K + XL_WV) * 2u + (h)]
#define XL_S(g, i) xl_xs[(((g) & 1u) * K + XL_WV) * 4u + (i)]
#if MUT == MUT_NOCLEAR
#define XL_CLEAR
#else
#define XL_CLEAR if (xl_lane == 0u) { XL_M(xl_g + 1u, 0u) = 0u; XL_M(xl_g + 1u, 1u) = 0u; }
#endif
#define XL_SYNC { XL_CLEAR GroupMemoryBarrierWithGroupSync(); xl_g++; }
#define XL_H 0x10u
#define XL_E 0x40u
#define XL_IN(n) ((n) < XL_E || ((n) >= 0x80000000u && ((n) & 0x7fffffffu) >= XL_H && ((n) & 0x7fffffffu) < XL_E))

[RootSignature(RS)]
[numthreads(TPAD, 1, 1)]
void main(uint gi : SV_GroupIndex, uint3 gid3 : SV_GroupID) {
    const uint gg = c_d * c_groups + gid3.x;
    const uint xl_flat = gi, xl_w = gi / W, xl_lane = gi % W;
    bool exec = xl_flat < T;   // ghost lanes: EXEC bit 0 at entry
    uint xl_g = 0u, next = 0u;
    // prologue (phase 0): generation 1 is the first one published
    if (xl_lane == 0u) { XL_S(0u, 0u) = 0u; XL_S(1u, 0u) = 0u; }
    if (xl_flat == 0u) { xl_xa[0] = 0u; xl_xa[1] = 0u; }
    XL_SYNC
    uint v = entry_v(gg, xl_flat);
    uint s_n = 0u, s_i = 0u, s_acc = 0u, s_lo = 0u, s_hi = 0u, s_r = 0u;
    bool m_save = false;
#if MUT == MUT_EXTRA
    bool xl_extra = false;
#endif
    if (next <= 0x00u) {   // ENTRY
        if (exec) v ^= in_x[gg * TPAD + xl_flat];
        s_n = in_n[gg * K + xl_w];   // scalar load of memory the dispatch does not write (P-const): per lane
        s_acc = gg * K + xl_w + c_salt;
        if (s_n == 0u) next = XL_E;
    }
    [loop] for (;;) {   // g-loop of the native loop [H, E): every thread of the group, the same number of rounds
        if (next >= 0x80000000u && (next & 0x7fffffffu) >= XL_H && (next & 0x7fffffffu) < XL_E) next &= 0x7fffffffu;
        if (next <= 0x10u) {   // H, publish half
            if (exec) v = lcg(v, s_i);
            if (xl_lane == ((s_i * 7u) & (W - 1u))) XL_S(xl_g, 1u) = v;   // v_readlane: one writer, EXEC plays no role
            m_save = exec;
            exec = exec && ((v >> 3) & 3u) != 0u;                        // v_cmpx
            if (exec) XL_S(xl_g, 0u) = xl_g;                            // "any" of the new EXEC
        }
        if (xl_lane == 0u && XL_IN(next)) xl_xa[xl_g & 1u] = xl_g;       // "my wave is still inside"
        XL_SYNC
#if MUT == MUT_BREAKOWN
        if (!XL_IN(next)) break;                                          // the wave's own decision: foxhound
#else
        if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;                  // no wave is inside: all leave together
#endif
        if (next <= 0x10u) {   // H, collect half
            s_r = XL_S(xl_g - 1u, 1u);
            bool any = XL_S(xl_g - 1u, 0u) == xl_g - 1u;
            if (!any) next = 0x30u;                                       // s_cbranch_execz J
        }
        if (next <= 0x20u) {   // R, publish half: the DPP operand by EVERY lane, the ballot of EXEC (fi:0)
            XL_V(xl_g, xl_lane) = v;
            if (exec) InterlockedOr(XL_M(xl_g, xl_lane >> 5), 1u << (xl_lane & 31u));
        }
#if MUT == MUT_IFSYNC
        if (exec) XL_SYNC
#elif MUT == MUT_GEN
        { XL_CLEAR GroupMemoryBarrierWithGroupSync(); }
#else
        XL_SYNC
#endif
        if (next <= 0x20u) {   // R, collect half: prepare_dpp row_shr:1, fi:0, bound_ctrl:1
            uint e_lo = XL_M(xl_g - 1u, 0u), e_hi = XL_M(xl_g - 1u, 1u);
            uint src = (xl_lane & ~15u) | ((xl_lane - 1u) & 15u);
            bool ok = (xl_lane & 15u) != 0u && ((src < 32u ? e_lo >> src : e_hi >> (src - 32u)) & 1u) != 0u;
#if MUT == MUT_SLOT
            uint t = ok ? XL_V(xl_g - 1u, (src + 1u) & (W - 1u)) : 0u;
#else
            uint t = ok ? XL_V(xl_g - 1u, src) : 0u;
#endif
            if (exec) v ^= t + s_r;
            s_acc += 1u;
        }
        if (next <= 0x30u) {   // J, publish half: ballot of VCC
            exec = m_save;
            bool vcc = exec && (v & 0x80u) != 0u;
            if (vcc) InterlockedOr(XL_M(xl_g, xl_lane >> 5), 1u << (xl_lane & 31u));
        }
        XL_SYNC
        if (next <= 0x30u) {   // J, collect half
            s_lo = XL_M(xl_g - 1u, 0u);
            s_hi = XL_M(xl_g - 1u, 1u);
            s_acc = mix(s_acc, s_lo, s_hi, s_r);
            if (exec) v += s_acc + mbcnt64(s_lo, s_hi, xl_lane);
            s_i++;
            if (s_i < s_n) next = 0x80000000u | XL_H;                     // backward branch: a tag, not a continue
        }
#if MUT == MUT_EXTRA
        if (next < XL_E) { if (xl_extra) next = XL_E; xl_extra = true; }
#else
        if (next < XL_E) next = XL_E;                                     // fell out of the bottom: the wave has left
#endif
    }
    if (next <= XL_E) {   // EXIT
        out_v[gg * TPAD + xl_flat] = v;
        if (xl_lane == 0u) store_scalars(gg * K + xl_w, s_acc, s_i, s_lo, s_hi, s_r, s_n);
        next = 0xffffffffu;
    }
    out_g[gg * TPAD + xl_flat] = xl_g;   // XL_HY_CHECK: equal in the group
}

#elif MODEL == 2
// ---- wave model: one host thread per console wave, the 64 lanes in series (registers as arrays) ----
bool bit64(uint lo, uint hi, uint l) { return ((l < 32u ? lo >> l : hi >> (l - 32u)) & 1u) != 0u; }
void set64(inout uint lo, inout uint hi, uint l) { if (l < 32u) lo |= 1u << l; else hi |= 1u << (l - 32u); }
[RootSignature(RS)]
[numthreads(K, 1, 1)]
void main(uint gi : SV_GroupIndex, uint3 gid3 : SV_GroupID) {
    const uint gg = c_d * c_groups + gid3.x, w = gi;
    uint v[64], snap[64];
    uint e_lo = 0u, e_hi = 0u, l;
    [loop] for (l = 0u; l < 64u; l++) {
        uint flat = w * 64u + l;
        v[l] = entry_v(gg, flat);
        if (flat < T) { v[l] ^= in_x[gg * TPAD + flat]; set64(e_lo, e_hi, l); }
    }
    uint s_n = in_n[gg * K + w], s_i = 0u, s_acc = gg * K + w + c_salt, s_lo = 0u, s_hi = 0u, s_r = 0u;
    if (s_n != 0u) {
        [loop] do {
            [loop] for (l = 0u; l < 64u; l++) if (bit64(e_lo, e_hi, l)) v[l] = lcg(v[l], s_i);
            s_r = v[(s_i * 7u) & 63u];
            uint x_lo = 0u, x_hi = 0u;
            [loop] for (l = 0u; l < 64u; l++) if (bit64(e_lo, e_hi, l) && ((v[l] >> 3) & 3u) != 0u) set64(x_lo, x_hi, l);
            if ((x_lo | x_hi) != 0u) {
                [loop] for (l = 0u; l < 64u; l++) snap[l] = v[l];
                [loop] for (l = 0u; l < 64u; l++) {
                    if (!bit64(x_lo, x_hi, l)) continue;
                    uint src = (l & ~15u) | ((l - 1u) & 15u);
                    bool ok = (l & 15u) != 0u && bit64(x_lo, x_hi, src);
                    v[l] ^= (ok ? snap[src] : 0u) + s_r;
                }
                s_acc += 1u;
            }
            uint c_lo = 0u, c_hi = 0u;
            [loop] for (l = 0u; l < 64u; l++) if (bit64(e_lo, e_hi, l) && (v[l] & 0x80u) != 0u) set64(c_lo, c_hi, l);
            s_lo = c_lo; s_hi = c_hi;
            s_acc = mix(s_acc, s_lo, s_hi, s_r);
            [loop] for (l = 0u; l < 64u; l++) if (bit64(e_lo, e_hi, l)) v[l] += s_acc + mbcnt64(s_lo, s_hi, l);
            s_i++;
        } while (s_i < s_n);
    }
    [loop] for (l = 0u; l < 64u; l++) out_v[gg * TPAD + w * 64u + l] = v[l];
    store_scalars(gg * K + w, s_acc, s_i, s_lo, s_hi, s_r, s_n);
}

#elif MODEL == 3
// ---- split wave = the "paired" form: console wave w = host wave w (threads 32w .. 32w + 31); console lane L = host
// lane L % 32, slot L / 32. Control flow is the console's scalar flow (wave-uniform), so the host wave stays whole: no
// group barrier, lane reads by WaveReadLaneAt. Written by hand for this test; it is the shape of an earlier layer's
// emit\bitcode\paired.rs and XCL's docs\wave64-on-wave32.md (one host lane holds console lanes l and l + 32, scalar
// work once). It rests on what D3D12 does not promise and MODEL 0 probes: [WaveSize(32)] host waves made of 32
// consecutive SV_GroupIndex values, full and converged at every WaveReadLaneAt.
[RootSignature(RS)]
[WaveSize(32)]
[numthreads(K * 32, 1, 1)]
void main(uint gi : SV_GroupIndex, uint3 gid3 : SV_GroupID) {
    const uint gg = c_d * c_groups + gid3.x, w = gi / 32u, hl = gi % 32u;
    const uint f0 = w * 64u + hl, f1 = f0 + 32u;
    bool e0 = f0 < T, e1 = f1 < T;
    uint v0 = entry_v(gg, f0), v1 = entry_v(gg, f1);
    if (e0) v0 ^= in_x[gg * TPAD + f0];
    if (e1) v1 ^= in_x[gg * TPAD + f1];
    uint s_n = in_n[gg * K + w], s_i = 0u, s_acc = gg * K + w + c_salt, s_lo = 0u, s_hi = 0u, s_r = 0u;
    uint bad = 0u;   // rounds in which the host wave was not whole
    if (s_n != 0u) {
        [loop] do {
            if (WaveActiveCountBits(true) != 32u) bad++;
            if (e0) v0 = lcg(v0, s_i);
            if (e1) v1 = lcg(v1, s_i);
            uint L = (s_i * 7u) & 63u;   // a wave scalar
#if MUT == MUT_SPLITMAP
            s_r = WaveReadLaneAt((L & 1u) ? v1 : v0, L >> 1);
#else
            s_r = WaveReadLaneAt(L < 32u ? v0 : v1, L & 31u);
#endif
            bool x0 = e0 && ((v0 >> 3) & 3u) != 0u, x1 = e1 && ((v1 >> 3) & 3u) != 0u;
            if (WaveActiveAnyTrue(x0 || x1)) {
                uint x_lo = WaveActiveBallot(x0).x, x_hi = WaveActiveBallot(x1).x;
                uint src = (hl & ~15u) | ((hl - 1u) & 15u);   // rows of 16 stay inside one slot
                uint t0 = WaveReadLaneAt(v0, src), t1 = WaveReadLaneAt(v1, src);
                bool ok = (hl & 15u) != 0u;
                if (x0) v0 ^= (ok && ((x_lo >> src) & 1u) ? t0 : 0u) + s_r;
                if (x1) v1 ^= (ok && ((x_hi >> src) & 1u) ? t1 : 0u) + s_r;
                s_acc += 1u;
            }
            s_lo = WaveActiveBallot(e0 && (v0 & 0x80u) != 0u).x;
            s_hi = WaveActiveBallot(e1 && (v1 & 0x80u) != 0u).x;
            s_acc = mix(s_acc, s_lo, s_hi, s_r);
            if (e0) v0 += s_acc + mbcnt64(s_lo, s_hi, hl);
            if (e1) v1 += s_acc + mbcnt64(s_lo, s_hi, hl + 32u);
            s_i++;
        } while (s_i < s_n);
    }
    out_v[gg * TPAD + f0] = v0;
    out_v[gg * TPAD + f1] = v1;
    if (hl == 0u) store_scalars(gg * K + w, s_acc, s_i, s_lo, s_hi, s_r, s_n);
    uint f = bad != 0u ? 1u : 0u;
    if (WaveGetLaneCount() != 32u) f |= 2u;
    if (WaveGetLaneIndex() != hl) f |= 4u;
    if (WaveReadLaneFirst(gi) != (gi & ~31u)) f |= 8u;
    out_g[gg * TPAD + f0] = f;
    out_g[gg * TPAD + f1] = 0u;
}
#endif
