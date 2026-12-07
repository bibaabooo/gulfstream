// own test program 7: wave intrinsics. On the console a wave is 64 lanes and holds the 64 threads of this
// group in order, so the console program's results are those of 64-lane waves. The host (32 lanes on this GPU)
// gets the same values spelled out as loops over the wave's threads (XL_HOST); the translation has to produce
// them from the console code.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
    uint i = id.x;
    uint a = A[i];
    uint v = a & 0xff;
    bool pick = (a & 3) != 0;
    uint ps, ts, pc, tc, last, lane, mx, ps2 = 0, tc2 = 0;
#ifdef XL_HOST
    uint base = i & ~63u;
    ps = 0; ts = 0; pc = 0; tc = 0; mx = 0;
    uint n2 = 0;
    for (uint j = 0; j < 64; j++) {
        uint aj = A[base + j];
        bool pj = (aj & 3) != 0;
        ts += aj & 0xff;
        tc += pj ? 1 : 0;
        mx = max(mx, aj);
        if (j < tid.x) { ps += aj & 0xff; pc += pj ? 1 : 0; }
        if (pj) { n2++; if (j < tid.x) ps2 += aj >> 4; }
    }
    last = A[base + 63];
    lane = tid.x;
    if (pick) tc2 = n2; else ps2 = 0;
#else
    ps = WavePrefixSum(v);
    ts = WaveActiveSum(v);
    pc = WavePrefixCountBits(pick);
    tc = WaveActiveCountBits(pick);
    mx = WaveActiveMax(a);
    last = WaveReadLaneAt(a, 63);
    lane = WaveGetLaneIndex();
    if (pick) {
        ps2 = WavePrefixSum(a >> 4);
        tc2 = WaveActiveCountBits(true);
    }
#endif
    O[i] = ps + (ts << 14) + (pc << 20) + (tc << 26);
    F[i] = last ^ (lane * 0x01010101u) ^ mx ^ (ps2 << 3) ^ (tc2 << 9);
}
