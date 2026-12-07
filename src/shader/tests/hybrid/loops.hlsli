// Loops whose trip counts differ per lane and per console wave, with wave operations inside, the program's own LDS and
// group barrier between them, and lanes that return early (src\shader\README.md 11.9, loops). In the per-lane forms
// these loops hold sites (g-loops, 11.4): every thread of the group makes the same rounds, the waves that have left
// make empty ones. The host (XL_HOST) spells each wave operation out: in round (k, q) the lanes still inside are the
// ones whose own trip counts reach it, as on the console, where a wave runs every round of a loop for the lanes left.
#ifndef XW
#define XW 64u
#endif
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
groupshared uint xl_shared[T];

// rounds of the outer loop: the same in a console wave (taken from its first thread's input), different per wave
uint xo_rounds(uint g, uint t) { uint w = t / XW; return (A[g * T + w * XW] + g + w) % 4u; }
// rounds of the inner loop of lane t in outer round k: its own (bits of its input)
uint xo_inner(uint g, uint t, uint k) { return (B[g * T + t] >> (k * 5u)) & 7u; }
uint xo_value(uint g, uint t, uint k, uint q) { return (A[g * T + t] + k * 31u + q * 7u) & 0xffffu; }

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint t = tid.x, g = gid.x, i = g * T + t;
    uint lane = t % XW, base = t - lane;
    uint acc = 0, nk = xo_rounds(g, t);
    for (uint k = 0; k < nk; k++) {
        uint nq = xo_inner(g, t, k), c = 0;
        for (uint q = 0; q < nq; q++) {
#ifdef XL_HOST
            uint s = 0, p = 0;
            for (uint j = 0; j < XW; j++) {
                uint tj = base + j;
                if (tj >= T || k >= xo_rounds(g, tj) || q >= xo_inner(g, tj, k)) continue;
                s += xo_value(g, tj, k, q);
                if (j < lane) p++;
            }
            c += s + (p << 20);
#else
            uint v = xo_value(g, t, k, q);
            c += WaveActiveSum(v) + (WavePrefixCountBits(true) << 20);
#endif
        }
        acc = acc * 3u + c;
    }
    xl_shared[t] = acc;
    GroupMemoryBarrierWithGroupSync();
    uint x = xl_shared[(t + XW) % T] ^ (xl_shared[T - 1u - t] << 3);
    if ((B[i] & 0x300u) == 0x100u) {
        // some lanes leave early; a whole wave when its first input says so
        O[i] = acc;
        return;
    }
    if (t / XW == 1u && (A[g * T + XW] & 8u) != 0u) {
        O[i] = acc + 1u;
        return;
    }
    O[i] = acc + x;
#ifdef XL_HOST
    uint m = 0;
    for (uint j = 0; j < XW; j++) {
        uint tj = base + j;
        if (tj < T && (B[g * T + tj] & 0x300u) != 0x100u) m = max(m, A[g * T + tj] ^ j);
    }
    F[i] = m;
#else
    F[i] = WaveActiveMax(A[i] ^ lane);
#endif
}
