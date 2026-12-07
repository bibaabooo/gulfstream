// dispatch 4 1 1
// own test program: LDS accesses past the group's allocation (RDNA2 ISA 3.6.1, 3.6.6). The program declares 64
// dwords (256 bytes); the console allocates LDS in 1 KiB blocks, so 256 dwords are reachable: reads past them return
// 0, writes and atomics past them have no effect and atomics return 0. Between the declared 64 and the allocated 256
// dwords the console reaches real LDS. XL_HOST states that rule over an array of the allocation's size.
// `limit` is 1000 at run time (xshader_gputest), so z = 0 without either compiler knowing it.
#define RS "CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b0) { uint bias; float scale; uint limit; uint width; };
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
#ifdef XL_HOST
groupshared uint g[256];
uint ld(uint i) { return i < 256u ? g[i] : 0u; }
void st(uint i, uint v) { if (i < 256u) g[i] = v; }
uint add(uint i, uint v) { uint o = 0u; if (i < 256u) InterlockedAdd(g[i], v, o); return o; }
void addn(uint i, uint v) { if (i < 256u) InterlockedAdd(g[i], v); }
void maxn(uint i, uint v) { if (i < 256u) InterlockedMax(g[i], v); }
uint xchg(uint i, uint v) { uint o = 0u; if (i < 256u) InterlockedExchange(g[i], v, o); return o; }
uint cmpx(uint i, uint c, uint v) { uint o = 0u; if (i < 256u) InterlockedCompareExchange(g[i], c, v, o); return o; }
#else
groupshared uint g[64];
uint ld(uint i) { return g[i]; }
void st(uint i, uint v) { g[i] = v; }
uint add(uint i, uint v) { uint o; InterlockedAdd(g[i], v, o); return o; }
void addn(uint i, uint v) { InterlockedAdd(g[i], v); }
void maxn(uint i, uint v) { InterlockedMax(g[i], v); }
uint xchg(uint i, uint v) { uint o; InterlockedExchange(g[i], v, o); return o; }
uint cmpx(uint i, uint c, uint v) { uint o; InterlockedCompareExchange(g[i], c, v, o); return o; }
#endif
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 tid : SV_GroupThreadID)
{
    uint z = limit - 1000u, t = tid.x, a = A[id.x];
    // fill the whole allocation: the declared 64 dwords and the 192 behind them
    for (uint k = 0; k < 4; k++) st(z + t + 64u * k, a * (k + 3u) + 0x1000u * k + 1u);
    GroupMemoryBarrierWithGroupSync();
    // past the allocation: stores and atomics without effect, atomics with return give 0
    st(z + 256u + t * 3u, 0xdead0000u | t);
    st(z + 0x3fffff00u + t, 0xbeef0000u | t);
    uint o1 = add(z + 300u + t, 5u);
    addn(z + 1024u + t, 7u);
    maxn(z + 4096u + t * 17u, 0xffffffffu);
    uint o2 = xchg(z + 257u + t, 0xabcd0000u | t);
    uint o3 = cmpx(z + 0x3ffffff0u + (t & 15u), 0u, 0x55u);
    // the last dword of the allocation, from every lane (an old clamp would also fold the accesses above into it)
    addn(z + 255u, 1u);
    add(z + 128u + (t & 7u), t);
    GroupMemoryBarrierWithGroupSync();
    uint base = id.x * 16u;
    O[base + 0] = ld(z + t);
    O[base + 1] = ld(z + 64u + t);
    O[base + 2] = ld(z + 128u + t);
    O[base + 3] = ld(z + 192u + t);
    O[base + 4] = ld(z + 255u);
    O[base + 5] = ld(z + 256u + t);
    O[base + 6] = ld(z + 300u + t * 11u);
    O[base + 7] = ld(z + 0x3fffff00u + t);
    O[base + 8] = ld(z + 0x40000000u - 1u - t);
    O[base + 9] = o1;
    O[base + 10] = o2;
    O[base + 11] = o3;
    O[base + 12] = ld(z + 4096u + t * 17u);
    F[id.x] = ld(z + 255u) ^ t;
}
