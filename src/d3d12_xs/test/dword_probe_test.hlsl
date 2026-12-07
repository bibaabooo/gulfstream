// dword_probe_test (translator 118, gate T2; src\d3d12_xs\README.md "Dword views"): what the host gives a translation
// through the views the device module writes since 118, without the module: StructuredBuffer<uint> on structured views of
// stride 4 at 4, 8 and 12 bytes past 16 (where raw views cannot start), stores and atomics with ranges, signed min/max
// through <int>, root views off 16 bytes, null dword views. Table: t0..t9 SRVs, u0..u4 UAVs; b0 {big, zero}; root SRV
// t0 space1, root UAV u0 space1. dword i of the data buffer holds 0x10000 + i.
StructuredBuffer<uint> a4 : register(t0);    // dword views at byte 4, 72 (8 mod 16), 140 (12 mod 16)
StructuredBuffer<uint> a8 : register(t1);
StructuredBuffer<uint> a12 : register(t2);
StructuredBuffer<uint> st24 : register(t6);   // (mismatch_cs only: a stride-24 view, the GBV control)
StructuredBuffer<uint> nul0 : register(t8);   // null dword view, NumElements 0
StructuredBuffer<uint> nul1 : register(t9);   // null dword view, NumElements 1
RWStructuredBuffer<uint> wnul0 : register(u3);   // null dword UAV, NumElements 0
RWStructuredBuffer<uint> wnul1 : register(u4);   // null dword UAV, NumElements 1
StructuredBuffer<uint> rootsrv : register(t0, space1);     // a root SRV at a GPU address 4 mod 16
RWStructuredBuffer<uint> rootuav : register(u0, space1);   // a root UAV at a GPU address 8 mod 16
RWStructuredBuffer<uint> w : register(u0);   // dword UAV at byte 84, 3 elements
RWStructuredBuffer<int> wi : register(u1);   // dword UAV at byte 164, 4 elements, declared int (signed min/max)
RWStructuredBuffer<uint> o : register(u2);   // results
cbuffer c : register(b0) { uint big; uint zero; };

[numthreads(1, 1, 1)] void main_cs() {
    uint n, st, k;
    a4.GetDimensions(n, st); o[0] = n; o[1] = st;
    for (k = 0; k < 6; k++) o[2 + k] = a4[k + zero];           // 5 in range, the 6th out
    o[8] = a4[big]; o[9] = a4[big >> 2];
    for (k = 0; k < 4; k++) o[10 + k] = a8[k + zero];          // 3 elements
    for (k = 0; k < 4; k++) o[14 + k] = a12[k + zero];         // 3 elements
    w[0 + zero] = 0xA0u; w[1 + zero] = 0xA1u; w[2 + zero] = 0xA2u; w[3 + zero] = 0xA3u; w[big] = 0xA5u;
    uint old;
    InterlockedAdd(w[1 + zero], 5u, old); o[18] = old;
    old = 0x55u; InterlockedAdd(w[7 + zero], 5u, old); o[19] = old;       // out of range
    old = 0x55u; InterlockedExchange(w[3 + zero], 9u, old); o[20] = old;  // out of range
    old = 0x55u; InterlockedCompareExchange(w[big], 0u, 9u, old); o[21] = old;
    old = 0x55u; InterlockedOr(w[3 + zero], 0xf0000000u, old); o[22] = old;
    int oi; InterlockedMin(wi[2 + zero], -1, oi); o[23] = (uint)oi;
    oi = 0x55; InterlockedMax(wi[9 + zero], 7, oi); o[24] = (uint)oi;     // out of range, signed
    for (k = 0; k < 4; k++) o[100 + k] = rootsrv[k + zero];
    rootuav[zero] = 0xB0u; rootuav[1u + zero] = 0xB1u;
    o[104] = rootuav[2u + zero];
    nul0.GetDimensions(n, st); o[110] = n; o[111] = nul0[zero];
    nul1.GetDimensions(n, st); o[112] = n; o[113] = nul1[zero];
    wnul0.GetDimensions(n, st); o[114] = n; wnul0[zero] = 7u; o[115] = wnul0[zero];
    wnul1.GetDimensions(n, st); o[116] = n; wnul1[zero] = 7u; o[117] = wnul1[zero];
    old = 0x55u; InterlockedAdd(wnul1[zero], 1u, old); o[118] = old;
    o[127] = 0x600DF00Du;
}

// The control of GPU-based validation: a stride-4 declaration on the stride-24 view must be reported (id 1387), or the
// main run's "0 messages" says nothing.
[numthreads(1, 1, 1)] void mismatch_cs() {
    o[0] = st24[zero];
    o[127] = 0x600DF00Du;
}
