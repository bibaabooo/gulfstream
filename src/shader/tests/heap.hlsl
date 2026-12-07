// target cs_6_6
// gpu --raw t0,u0 --typed 1 42
// offline refused: the ACO cook's compute metadata does not say which heap load is a CBV, an SRV or a UAV (README 9)
// own test program: resources taken from the descriptor heap by index (SM 6.6 ResourceDescriptorHeap; the title's
// root layout "resource heap pointer"): a constant buffer (uniform and per-thread offsets), a raw buffer, a typed
// buffer, a written raw buffer with stores and atomics. The indices come from root constants (0x1000, 0x1001 on the
// bench), so the compiler cannot fold them; the bench's heap holds the table: b0, t0, t1, u0, u1 at 0..4.
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b1), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b1) { uint k0, k1; };
struct CB { uint4 c[16]; };
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    uint z = k0 & 1u, o = k1 & 1u;  // 0 and 1
    ConstantBuffer<CB> C = ResourceDescriptorHeap[z];
    ByteAddressBuffer A = ResourceDescriptorHeap[z + 1u];
    Buffer<uint> T = ResourceDescriptorHeap[o + 1u];
    RWByteAddressBuffer O = ResourceDescriptorHeap[z + 3u];
    uint a = A.Load(id * 4u), t = T[id ^ 5u];
    uint c = C.c[id & 15u].x + C.c[3].w;
    if (id >= 64u) O.Store(id * 4u, a * 3u + t + c);
    else O.InterlockedXor((id & 15u) * 4u, a ^ t);
    P[id] = A.Load(((t + id) & 1023u) * 4u) ^ T[(a + 7u) & 1023u] ^ C.c[(a >> 3) & 15u].y;
}
