// Wave operations under a branch that is empty in some waves (src\shader\README.md 11.9, reduce): the cross-lane
// classes the console compiler emits for them (DPP rows, permlanex16, readlane, ballots read as numbers, mbcnt,
// readfirstlane, ds_bpermute), in groups of T threads with XW console lanes per wave. The host (XL_HOST) spells each
// operation out as a loop over the threads of the console wave, so every model must give the console's results.
#ifndef XW
#define XW 64u
#endif
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);

// a lane takes part when its wave is not one of the empty ones and a bit of its input says so
bool xr_in(uint g, uint t) { return ((g + t / XW) % 3u) != 0u && (B[g * T + t] & 3u) != 0u; }

[RootSignature(RS)]
[numthreads(T, 1, 1)]
void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint t = tid.x, g = gid.x, i = g * T + t;
    uint a = A[i], b = B[i];
    bool in_ = xr_in(g, t);
    uint r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0, r6 = 0, r7 = 0;
#ifdef XL_HOST
    uint lane = t % XW, base = t - lane;
    if (in_) {
        uint sum = 0, mn = 0xffffffffu, mx = 0, bor = 0, band = 0xffffffffu, pre = 0, pc = 0, cnt = 0, blo = 0, bhi = 0, first = 0xffffffffu;
        for (uint j = 0; j < XW; j++) {
            uint tj = base + j;
            if (tj >= T || !xr_in(g, tj)) continue;
            uint aj = A[g * T + tj], bj = B[g * T + tj];
            sum += aj, mn = min(mn, bj), mx = max(mx, bj), bor |= bj, band &= bj | 0x0f0f0f0fu;
            if (j < lane) pre += aj, pc += aj & 1u;
            cnt += (aj & 2u) != 0u ? 1u : 0u;
            if ((bj & 4u) != 0u) { if (j < 32u) blo |= 1u << j; else bhi |= 1u << (j - 32u); }
            if (first == 0xffffffffu) first = tj;
        }
        r0 = sum;
        r1 = mn ^ mx;
        r2 = bor + band;
        r3 = pre;
        r4 = pc + (cnt << 8);
        r5 = blo ^ (bhi * 3u);
        r6 = B[g * T + base + 5u];
        r7 = B[g * T + first];
    }
#else
    if (in_) {
        r0 = WaveActiveSum(a);
        r1 = WaveActiveMin(b) ^ WaveActiveMax(b);
        r2 = WaveActiveBitOr(b) + WaveActiveBitAnd(b | 0x0f0f0f0fu);
        r3 = WavePrefixSum(a);
        r4 = WavePrefixCountBits((a & 1u) != 0u) + (WaveActiveCountBits((a & 2u) != 0u) << 8);
        uint4 bal = WaveActiveBallot((b & 4u) != 0u);
        r5 = bal.x ^ (bal.y * 3u);
        r6 = WaveReadLaneAt(b, 5);
        r7 = WaveReadLaneFirst(b);
    }
#endif
    O[i] = r0 + r3 * 7u + (r4 << 12);
    F[i] = r1 ^ (r2 * 5u) ^ (r5 << 1) ^ (r6 * 13u) ^ (r7 * 0x9e3779b9u);
}
