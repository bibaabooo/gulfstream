// LDS, group barriers and wave operations in ONE loop of a group of two console waves (src\shader\README.md 11.16):
// the loop holds the program's barriers (a g-loop in the per-lane forms, 11.4), reductions over lanes that a
// lane-divergent test leaves (ballots and lane reads between the barriers), and a per-lane inner loop with a
// reduction of its own (a plain loop inside the g-loop). The trip count is the same for the group, as the console
// requires of a loop that holds a barrier; the inner trip counts are the lanes' own. The host (XL_HOST) spells each
// wave operation out over the lanes of the console wave.
#ifndef XW
#define XW 64u
#endif
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint xl_shared[T];

uint xg_value(uint g, uint t, uint k, uint q) { return (A[g * T + t] + k * 31u + q * 7u) & 0xffffu; }
bool xg_live(uint g, uint t, uint k) { return ((B[g * T + t] >> k) & 1u) != 0u; }
uint xg_inner(uint g, uint t, uint k) { return (B[g * T + t] >> (8u + k * 3u)) & 3u; }

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint t = tid.x, g = gid.x, i = g * T + t;
    uint lane = t % XW, base = t - lane;
    xl_shared[t] = A[i];
    GroupMemoryBarrierWithGroupSync();
    uint n = (A[g * T] & 3u) + 2u;  // the same for the group
    uint acc = 0;
    for (uint k = 0; k < n; k++) {
        uint x = xl_shared[(t + k + 1u) % T];
        GroupMemoryBarrierWithGroupSync();
        uint c = 0;
        if (xg_live(g, t, k)) {
#ifdef XL_HOST
            uint s = 0, p = 0;
            for (uint j = 0; j < XW; j++) {
                uint tj = base + j;
                if (tj >= T || !xg_live(g, tj, k)) continue;
                s += xg_value(g, tj, k, 0u);
                if (j < lane) p++;
            }
            c = s + (p << 20);
#else
            c = WaveActiveSum(xg_value(g, t, k, 0u)) + (WavePrefixCountBits(true) << 20);
#endif
        }
        uint nq = xg_inner(g, t, k);
        for (uint q = 0; q < nq; q++) {
#ifdef XL_HOST
            uint m = 0;
            for (uint j = 0; j < XW; j++) {
                uint tj = base + j;
                if (tj >= T || q >= xg_inner(g, tj, k)) continue;
                m = max(m, xg_value(g, tj, k, q + 1u));
            }
            c += m;
#else
            c += WaveActiveMax(xg_value(g, t, k, q + 1u));
#endif
        }
        acc = acc * 3u + c;
        xl_shared[t] = x * 3u + k + (acc & 0xffu);
        GroupMemoryBarrierWithGroupSync();
    }
    O[i] = xl_shared[t] ^ acc;
    F[i] = xl_shared[T - 1u - t];
}
