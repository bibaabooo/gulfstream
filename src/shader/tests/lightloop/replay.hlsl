// A compute group supplies the lane addresses of a specified pixel wave. Nothing
// in this test asks the host rasterizer to reproduce the console's quad packing.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
RWStructuredBuffer<uint> Output : register(u0);
#ifndef LANES
#define LANES 32
#endif

struct Pixel {
    uint first, last, word;
    bool entered, covered, present;
};

Pixel pixel(uint group, uint lane)
{
    uint quad = lane / 4;
    uint anchor = (group >> 4) & 7;
    bool a = quad == anchor;
    bool b = quad == (anchor ^ (LANES / 8 + 1)) && (group & 1) != 0;
    bool partial = (group & 2) != 0;
    bool reverse = (group & 4) != 0;
    Pixel p;
    p.entered = a || b;
    p.covered = p.entered && (!partial || (lane & 3) == (a ? 0u : 2u));
    p.first = (a != reverse) ? 2 : 5;
    p.last = p.first;
    p.word = a ? 0x24 : 0xa0;
    if (group & 8) p.word &= 1u << p.first;
    p.present = !(group & (2048 / LANES)) || a;
    // Non-voting helpers and vacant lanes carry attractive garbage in both tables.
    if (!p.covered) {
        p.first = 0;
        p.last = 7;
        p.word = 0xff;
    }
    return p;
}

[RootSignature(RS)]
[numthreads(LANES, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint group = id.x / LANES, lane = id.x % LANES;
    Pixel p = pixel(group, lane);
#ifdef XL_HOST
#ifdef WORD_BOUNDARY
    // With first=31, last=33 and both words present, word 1 starts at bit 0
    // and the native BFM takes all three bits of the total span.
    uint trace = 0;
    for (uint light = 31; light <= 34; ++light) {
#ifdef STRICT_INTERVAL
        if (light > 33) continue;
#endif
        trace = trace * 16 + (light % 32) + 1;
    }
    Output[id.x] = p.covered && p.present ? trace : 0;
#else
    // Enumerate members and individual light IDs. This reference has no DPP,
    // scalar mask iteration, fixed-lane read or dependency on host wave width.
    uint lo = 32, hi = 0, wordUnion = 0;
    for (uint i = 0; i < LANES; ++i) {
#ifdef SOLO
        if (i / 4 != lane / 4) continue;
#endif
        Pixel other = pixel(group, i);
        if (!other.covered) continue;
        lo = min(lo, other.first);
        hi = max(hi, other.last);
        if (other.present) wordUnion |= other.word;
    }
    uint visits = 0;
    bool observed = p.covered;
    for (uint light = 0; light < 8; ++light) {
        bool inRange = light >= lo && light <= hi;
#if defined(OR_ONLY) || defined(SUPERSET)
        inRange = true;
#endif
#if defined(OR_ONLY) && defined(SOLO)
        inRange = (wordUnion & (1u << light)) != 0;
#endif
#ifdef OBSERVE_HELPERS
        observed = p.entered;
        inRange = (wordUnion & (1u << light)) != 0;
#endif
        if (observed && p.present && inRange && (p.word & (1u << light)))
            visits = visits * 16 + light + 1;
    }
    Output[id.x] = visits;
#endif
#else
    uint input = p.first | (p.last << 3) | (p.word << 6) |
                 (uint(p.entered) << 14) | (uint(p.covered) << 15) | (uint(p.present) << 16);
    // The replay builder replaces this single checked XOR with the native loop.
    Output[id.x] = input ^ 0x4c495445u;
#endif
}
