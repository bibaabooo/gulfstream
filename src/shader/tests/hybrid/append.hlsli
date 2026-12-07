// Appends from two nested per-lane loops of one console wave (src\shader\README.md 11.18, the shape of the title's
// a6ddaf8cac41724f): each lane runs its own number of outer rounds and, in each, its own number of inner rounds; a
// lane that takes a round appends one word to its group's list: the wave counts its appending lanes, its first lane
// adds that count to the group's counter with an atomic that returns the old value, every lane reads the old value
// from the first lane and stores at old + its prefix. No group barrier. The console wave keeps the rounds in order
// (outer k, then inner q, the lanes that still run them), so the list's order is fixed; the host (XL_HOST) recounts
// every earlier round over the lanes of the wave. Groups of one wave (T = XW = 64); some lanes leave at entry.
#ifndef XW
#define XW 64u
#endif
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);

#define CAP 512u
uint xa_live(uint g) { return 40u + (A[g * T] % 25u); }  // lanes below this run; the others leave at entry
uint xa_outer(uint g, uint t) { return 1u + A[g * T + t] % 3u; }
uint xa_inner(uint g, uint t, uint k) { return ((B[g * T + t] >> (k * 2u)) & 3u) % 3u; }  // 0, 1 or 2 rounds
bool xa_take(uint g, uint t, uint k, uint q) { return ((B[g * T + t] >> (8u + k * 3u + q)) & 1u) != 0u; }
#ifdef XL_HOST
// appends of round (k, q) by the lanes below `upto`
uint xa_count(uint g, uint k, uint q, uint upto) {
    uint n = 0;
    for (uint j = 0; j < upto; j++)
        if (j < xa_live(g) && k < xa_outer(g, j) && q < xa_inner(g, j, k) && xa_take(g, j, k, q)) n++;
    return n;
}
#endif

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint t = tid.x, g = gid.x;
#ifdef XL_HOST
    uint first = F[g];  // the counter before the group's appends (every thread reads it before the barrier)
    DeviceMemoryBarrierWithGroupSync();
    if (t < xa_live(g)) {
        uint before = 0;  // appends of the rounds before (k, q), in the console wave's order
        for (uint k = 0; k < xa_outer(g, t); k++) {
            uint qmax = 0;  // the inner rounds the wave runs in outer round k: the most any lane in that round needs
            for (uint j = 0; j < xa_live(g); j++)
                if (k < xa_outer(g, j)) qmax = max(qmax, xa_inner(g, j, k));
            for (uint q = 0; q < qmax; q++) {
                if (q < xa_inner(g, t, k) && xa_take(g, t, k, q))
                    O[g * CAP + ((first + before + xa_count(g, k, q, t)) & (CAP - 1u))] = t | (k << 8) | (q << 16) | (A[g * T + t] << 24);
                before += xa_count(g, k, q, T);
            }
        }
    }
    if (t == 0u) {
        uint total = 0;
        for (uint k = 0; k < 3u; k++)
            for (uint q = 0; q < 2u; q++) total += xa_count(g, k, q, T);
        F[g] = first + total;
    }
#else
    if (t < xa_live(g)) {
        uint nk = xa_outer(g, t);
        for (uint k = 0; k < nk; k++) {
            uint nq = xa_inner(g, t, k);
            for (uint q = 0; q < nq; q++) {
                if (xa_take(g, t, k, q)) {
                    uint n = WaveActiveCountBits(true);
                    uint p = WavePrefixCountBits(true);
                    uint old = 0;
                    if (WaveIsFirstLane()) InterlockedAdd(F[g], n, old);
                    old = WaveReadLaneFirst(old);
                    O[g * CAP + ((old + p) & (CAP - 1u))] = t | (k << 8) | (q << 16) | (A[g * T + t] << 24);
                }
            }
        }
    }
#endif
}
