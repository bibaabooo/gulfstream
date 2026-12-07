// Independent pixel replay. Enumerate the specified group and candidate IDs.
// gfx_test draws a single vertex instance or dispatches the single-triangle mesh fixture.
struct Output { uint4 a : SV_Target0; uint4 b : SV_Target1; float4 c : SV_Target2; };
[WaveOpsIncludeHelperLanes]
#ifdef MESH
float4 main(float4 position : SV_Position) : SV_Target0 {
    uint primitive = 0; // mesh_basic dispatches a single triangle
#else
Output main(float4 position : SV_Position, uint primitive : SV_PrimitiveID) {
#endif
    uint2 p = uint2(position.xy);
    uint lane = WaveGetLaneIndex(), base = lane & ~7u;
    uint first = QuadReadLaneAt(lane, 0);
    uint4 live = WaveActiveBallot(true);
    bool full = ((live[base / 32] >> (base % 32)) & 255u) == 255u;
    bool pair = full;
    uint local = ((p.x ^ p.y) & 2) ? 5 : 2;
    uint privateWord = (p.x & 1) ? 36 : 4;
    uint lo = IsHelperLane() ? ~0u : local, hi = IsHelperLane() ? 0 : local;
    uint qmin = min(lo, QuadReadAcrossX(lo)), qmax = max(hi, QuadReadAcrossX(hi));
    qmin = min(qmin, QuadReadAcrossY(qmin));
    qmax = max(qmax, QuadReadAcrossY(qmax));
    uint groupMin = ~0u, groupMax = 0;
    [unroll] for (uint j = 0; j < 8; ++j) {
        uint member = full ? base + j : lane;
        uint2 pos = WaveReadLaneAt(p, member);
        uint neighborFirst = WaveReadLaneAt(first, member);
        pair &= WaveReadLaneAt(primitive, member) == primitive && all((pos >> 2) == (p >> 2));
        pair &= neighborFirst == (member & ~3u) && (j & 3u) == ((pos.x & 1) | ((pos.y & 1) << 1));
        pair &= all((pos >> 1) == (p >> 1)) == ((j >> 2) == ((lane >> 2) & 1));
        groupMin = min(groupMin, WaveReadLaneAt(lo, member));
        groupMax = max(groupMax, WaveReadLaneAt(hi, member));
    }
#ifdef SOLO
    pair = false;
#endif
    lo = pair ? groupMin : qmin;
    hi = pair ? groupMax : qmax;
    uint trace = 0;
    for (uint i = 0; i < 8; ++i) {
#ifndef OR_ONLY
        if (i < lo || i > hi) continue;
#endif
        if (privateWord & (1u << i)) trace = trace * 16 + i + 1;
    }
#ifdef MESH
    return float(trace);
#else
    Output o; o.a = trace; o.b = trace; o.c = 0; return o;
#endif
}
