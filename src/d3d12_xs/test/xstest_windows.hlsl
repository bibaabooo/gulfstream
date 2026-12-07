// Kernels of `xstest --windows` (xstest_windows.cpp): host DXIL declared by the binding rule (src\shader\xs_rootsig.h):
// root parameter p is space 100 + p, a table's entry k register k. Every thread of a group of 64 stores one word, so a
// dispatch fills the 256-byte slice of title memory behind a UAV with one value.
#ifdef XL_WINDOWS_HEAP
// Two tables of one UAV, three root constants, and a UAV read from the heap by index (SM 6.6; the root signature has
// CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED).
// (dword views, translator 118: the module writes these UAVs as structured views of stride 4)
RWStructuredBuffer<uint> t0 : register(u0, space100);
RWStructuredBuffer<uint> t1 : register(u0, space101);
cbuffer Constants : register(b0, space102) {
    uint value;
    uint mask;
    uint heap_index;
};
[numthreads(64, 1, 1)] void heap_cs(uint3 id : SV_DispatchThreadID) {
    if (mask & 1) t0[id.x] = value;
    if (mask & 2) t1[id.x] = value + 1;
    RWStructuredBuffer<uint> indexed = ResourceDescriptorHeap[heap_index];
    indexed[id.x] = value + 3;
}
#elif defined(XL_WINDOWS_CTWINS)
// xstest --windows case 14 (xstest_windows.cpp): compute channel-class twins of translator 104 (F1), one program for the
// CONSOLE compiler. The HLSL types only shape the console code; the translator sees the console code alone and declares
// each typed view by its use. Every view here is one the rules before 104 kept out of the twins: a 2D-array read passed
// through (no evidence), a Texture3D read with float arithmetic, a typed buffer read with integer arithmetic, a
// Texture2D read once as integers and once as floats (refused before 104: "both as floats and as integers"), a store
// with float evidence (Texture2D), a store with integer evidence (2D array), a UAV read and written (integer
// arithmetic), a typed buffer store with float evidence, a d16 store (its halves: zero-extended for an integer view,
// widened for a float one), and the program also reads a typed view from the heap by index
// (fixed-table views of such programs had no twins). With twins each reads and writes the bound view's own bits.
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), DescriptorTable(SRV(t0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE), " \
           "UAV(u0, numDescriptors=6, flags=DESCRIPTORS_VOLATILE)), RootConstants(num32BitConstants=3, b0)"
Texture2DArray<uint4> arr_open : register(t0);
Texture3D<float4> vol_float : register(t1);
Buffer<uint4> buf_int : register(t2);
Texture2D<uint4> tex_mixed : register(t3);
RWByteAddressBuffer out_raw : register(u0);
RWTexture2D<float4> st_float : register(u1);
RWTexture2DArray<uint4> st_int : register(u2);
RWTexture2D<uint4> rmw : register(u3);
RWBuffer<float4> st_buf : register(u4);
RWTexture2D<uint16_t4> st_half : register(u5);   // a d16 store (16-bit halves; -enable-16bit-types)
cbuffer Constants : register(b0) {
    uint salt;
    uint heap_index;
    uint origin;   // 0 (run-time coordinates: the console compiler packs constant ones as 16-bit halves)
};
[RootSignature(RS)] [numthreads(64, 1, 1)] void cs_ctwins(uint3 id : SV_DispatchThreadID) {
    // o is 0 at run time but per lane to the compiler: the values stay in vector registers (a group the compiler knows
    // to be uniform moves integer uses into scalar registers through v_readfirstlane, which is no evidence). Every lane
    // reads and writes the same texels with the same values.
    const uint o = origin * id.x;
    const uint4 a = arr_open.Load(int4(o, o, o + 1, 0));
    const float4 v = vol_float.Load(int4(o, o, o, 0));
    const uint4 b = buf_int[o];
    const uint4 m1 = tex_mixed.Load(int3(o, o, 0));
    const uint4 m2 = tex_mixed.Load(int3(o + 1, o, 0));
    Texture2D<uint4> indexed = ResourceDescriptorHeap[heap_index];
    const uint4 h = indexed.Load(int3(o, o, 0));
    out_raw.Store4(0, a);
    out_raw.Store4(16, uint4(asuint(v.x * 2.0f), asuint(v.x + 1.0f), h.x, salt));
    out_raw.Store4(32, uint4(b.x + salt, b.y + salt, b.w + salt, 0x5A5A5A5Au));
    out_raw.Store4(48, uint4(m1.x + salt, asuint(asfloat(m2.x) * 2.0f), m1.w, 0xA5A5A5A5u));
    st_float[uint2(o, o)] = float4(v.x * 0.5f, v.x + 1.0f, 2.0f, v.x * 4.0f);
    st_int[uint3(o, o, o + 1)] = uint4(b.x + 3u, b.y ^ 5u, b.z, b.w ^ salt);
    const uint4 r = rmw[uint2(o, o)];
    rmw[uint2(o, o)] = uint4(r.x + 1u, r.y + 1u, r.z, r.w + 2u);
    st_buf[o + 1] = float4(v.x + 0.5f, 3.0f, v.x * 8.0f, 0.25f);
    st_half[uint2(o, o)] = uint16_t4(b.x >> 16, b.y >> 16, (b.w >> 16) ^ salt, a.x);
}
#elif defined(XL_WINDOWS_GTWINS)
// xstest --windows case 13 (xstest_windows.cpp): graphics channel-class twins (translator 106), a pair for the CONSOLE
// compiler. The HLSL types below only shape the console code; the translator sees the console code alone and declares
// each typed view by its use: buf_open and tex_open are passed through (no evidence), buf_float meets float arithmetic,
// tex_int integer arithmetic, and the vertex stage passes buf_vertex through. With twins every one of them reads the
// bound view's own result, whatever its class. ps_sampled samples tex_sampled (a sampler needs float channels): no
// twin, so an integer view there stays refused by name.
#define RS "DescriptorTable(SRV(t0, numDescriptors=6, flags=DESCRIPTORS_VOLATILE)), RootConstants(num32BitConstants=1, b0), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT)"
Buffer<uint4> buf_open : register(t0);
Buffer<float4> buf_float : register(t1);
Texture2D<uint4> tex_open : register(t2);
Texture2D<uint4> tex_int : register(t3);
Buffer<uint4> buf_vertex : register(t4);
Texture2D<float4> tex_sampled : register(t5);
SamplerState point_sampler : register(s0);
cbuffer Constants : register(b0) {
    uint salt;
};
struct GtVertex {
    float4 position : SV_Position;
    nointerpolation uint4 vertex : VERTEXBITS;
};
struct GtPixel {
    uint4 a : SV_Target0;
    uint4 b : SV_Target1;
};
[RootSignature(RS)] GtVertex vs_gtwins(uint id : SV_VertexID) {
    GtVertex o;
    o.position = float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.5, 1.0);
    o.vertex = buf_vertex[0];
    return o;
}
[RootSignature(RS)] GtPixel ps_gtwins(GtVertex v) {
    GtPixel o;
    const uint4 x = buf_open[0];
    const float4 f = buf_float[0];
    const uint4 t = tex_open.Load(int3(0, 0, 0));
    const uint4 n = tex_int.Load(int3(0, 0, 0));
    o.a = uint4(x.x, x.w, asuint(f.x * 2.0f + f.y), t.x);
    o.b = uint4(n.x + salt, v.vertex.x, v.vertex.w, t.w);
    return o;
}
[RootSignature(RS)] GtPixel ps_sampled(GtVertex v) {
    GtPixel o;
    o.a = asuint(tex_sampled.SampleLevel(point_sampler, float2(0.5, 0.5), 0));   // (srvfix2: all four channels)
    o.b = uint4(v.vertex.x, v.vertex.w, salt, 0);
    return o;
}
#elif defined(XL_WINDOWS_TYPED)
// xstest --windows case 12 (xstest_windows.cpp): a graphics pair for the CONSOLE compiler (translated by the module).
// The pixel stage reads an R32_UINT typed buffer through table 0 (a fixed-table typed view, checked at every draw), or
// with XL_WINDOWS_TYPED_HEAP from the heap by index (a typed view outside a fixed table), and writes it into an
// R32G32B32A32_UINT target. The vertex stage covers the viewport with one triangle from SV_VertexID alone.
#ifdef XL_WINDOWS_TYPED_HEAP
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), DescriptorTable(SRV(t0, flags=DESCRIPTORS_VOLATILE)), RootConstants(num32BitConstants=2, b0)"
#else
#define RS "DescriptorTable(SRV(t0, flags=DESCRIPTORS_VOLATILE)), RootConstants(num32BitConstants=2, b0)"
#endif
Buffer<uint> source : register(t0);
cbuffer Constants : register(b0) {
    uint salt;
    uint heap_index;
};
[RootSignature(RS)] float4 vs_typed(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.5, 1.0);
}
[RootSignature(RS)] uint4 ps_typed(float4 position : SV_Position) : SV_Target0 {
#ifdef XL_WINDOWS_TYPED_HEAP
    Buffer<uint> indexed = ResourceDescriptorHeap[heap_index];
    return uint4(indexed[0] ^ salt, salt, 0x1234567u, 0xC0DEu);
#else
    return uint4(source[0] ^ salt, salt, 0x1234567u, 0xC0DEu);
#endif
}
#elif defined(XL_WINDOWS_WIDE)
// One table of 256 UAVs (the title's widest tables are 246-261 entries): entries 0 and 255 are stored through.
RWStructuredBuffer<uint> first_uav : register(u0, space100);   // (dword views, translator 118)
RWStructuredBuffer<uint> last_uav : register(u255, space100);
cbuffer Constants : register(b0, space101) {
    uint value;
    uint unused;
};
[numthreads(64, 1, 1)] void wide_cs(uint3 id : SV_DispatchThreadID) {
    first_uav[id.x] = value;
    last_uav[id.x] = value + 0x8000;
}
#else
// Three tables of one UAV each and two root constants: table k (bit k of `mask`) stores value + k.
RWStructuredBuffer<uint> t0 : register(u0, space100);   // (dword views, translator 118)
RWStructuredBuffer<uint> t1 : register(u0, space101);
RWStructuredBuffer<uint> t2 : register(u0, space102);
cbuffer Constants : register(b0, space103) {
    uint value;
    uint mask;
};
[numthreads(64, 1, 1)] void windows_cs(uint3 id : SV_DispatchThreadID) {
    if (mask & 1) t0[id.x] = value;
    if (mask & 2) t1[id.x] = value + 1;
    if (mask & 4) t2[id.x] = value + 2;
}
#endif
