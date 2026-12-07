// target cs_6_6
// gpu --raw t0,u0 --typed 1 42
// own test program: a heap descriptor that the ACO cook copies (its raw rewrite of a buffer view: s_mov of word 0,
// words 1..3 edited in other registers) and whose own registers are then reloaded with another heap descriptor while
// the copy is still read (the title's compute programs, e.g. 3f56f21f75289186 +0xf78). The second view's index
// depends on a value loaded uniformly through the first (s_buffer_load from the original registers), the first's
// per-thread read after it depends on a value loaded through the second. Indices from root constants (0, 1 on the
// bench: z = 0), the bench's heap holds b0, t0, t1, u0, u1 at 0..4.
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b1), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b1) { uint k0, k1; };
RWByteAddressBuffer Q : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    uint z = k0 & 1u;  // 0
    ByteAddressBuffer A = ResourceDescriptorHeap[z + 1u];
    uint a = A.Load(id * 4u);
    uint u = A.Load(60u + (WaveActiveMax(a) & z) * 4u);
    Buffer<uint> T = ResourceDescriptorHeap[2u + (u & z)];
    uint t = T[id ^ 5u];
    uint b = A.Load(((t + id) & 1023u) * 4u);
    ByteAddressBuffer C = ResourceDescriptorHeap[1u + (WaveActiveMin(t) & z)];  // (keeps the heap base live)
    uint c = C.Load((id * 7u & 1023u) * 4u);
    Q.Store(id * 4u, a ^ (b * 3u) ^ t);
    P[id] = u ^ (c << 1) ^ b;
}
