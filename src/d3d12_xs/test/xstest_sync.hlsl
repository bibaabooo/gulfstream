// The kernel of `xstest --sync` case handoff_mid (xstest_sync.cpp): host DXIL declared by the binding rule
// (src\shader\xs_rootsig.h): root parameter 0 a table of one UAV (u0, space 100), 1 three root constants (b0, space 101),
// 2 and 3 root UAVs (u0, spaces 102 and 103).
// mode 0 (the compute list, before and after its cut): `token` at `at` through the table, and the other queue's word 0
//   xor `token` at `at` through the second root UAV;
// mode 1 (the direct queue, between the compute list's write and its wait): what the compute list's first part wrote
//   through the table (word 0) into aux word 1, then `token` into aux word 0.
RWStructuredBuffer<uint> table_out : register(u0, space100);   // (dword views, translator 118: the module writes it as a structured view of stride 4)
cbuffer Constants : register(b0, space101) {
    uint mode;
    uint token;
    uint at;
};
RWByteAddressBuffer aux : register(u0, space102);
RWByteAddressBuffer root_out : register(u0, space103);
[numthreads(1, 1, 1)] void cut_cs() {
    if (mode == 0) {
        table_out[at >> 2] = token;
        root_out.Store(at, aux.Load(0) ^ token);
    } else {
        aux.Store(4, table_out[0]);
        aux.Store(0, token);
    }
}

// Case targets_cut (a direct list with render targets bound, cut twice, and a cut refused): a triangle over the whole
// target; the pixel shader writes `draw_value` into the pixels of column `draw_column` (16 pixels wide) only. Root
// parameter 0: two root constants (b0, space 100).
cbuffer DrawConstants : register(b0, space100) {
    uint draw_value;
    uint draw_column;
};
float4 draw_vs(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
uint draw_ps(float4 position : SV_Position) : SV_Target {
    if ((uint)position.x / 16 != draw_column) discard;
    return draw_value;
}

// Cases slow_producer and ahead (branch gatefix, README "Gates that do not open"): a producer that runs long before the
// write a consumer waits for. Root parameter 0 three root constants (b0, space 100), 1 and 2 root UAVs (u0, spaces 101
// and 102). Mode 0 (the producer): the word at `slow_at` of `chain` goes through `slow_count` steps of an LCG (one
// thread, a dependent chain: about 50 ms per dispatch at the calibrated count), then + slow_at + 1. Mode 1 (the
// consumer): the word at byte `slow_count` of `chain_in` (root SRV, parameter 3) is copied to byte `slow_at` of `copies`.
cbuffer SlowConstants : register(b0, space100) {
    uint slow_mode;
    uint slow_count;
    uint slow_at;
};
RWByteAddressBuffer chain : register(u0, space101);   // the producer: its words; the consumer: its copies
RWByteAddressBuffer copies : register(u0, space102);  // (bound to the queue's own memory too: see xstest_sync.cpp)
ByteAddressBuffer chain_in : register(t0, space103);  // the producer's words, read only (the consumer)
[numthreads(1, 1, 1)] void slow_cs() {
    if (slow_mode == 0) {
        uint x = chain.Load(slow_at);
        for (uint i = 0; i < slow_count; ++i) {
            x = x * 1664525u + 1013904223u;
        }
        chain.Store(slow_at, x + slow_at + 1);
    } else {
        copies.Store(slow_at, chain_in.Load(slow_count));
    }
}
