// gpu --stride 0 80 --typed 1 42 --raw u0
// own test program: buffer sizes read from the descriptor (NUM_RECORDS, word 2) as data (README.md 2c): GetDimensions of
// a structured buffer of 80-byte elements (the bench's t0 view: 204 elements; the translation's raw view the same bytes),
// a typed buffer, a written raw buffer and a written structured buffer, used as numbers, to clamp indices (the title's
// `min(i, n - 1)`) and to address the last element (the title's `n * 80 - 80` byte offset).
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
struct S { uint4 a, b, c, d, e; };
StructuredBuffer<S> A : register(t0);
Buffer<uint> B : register(t1);
RWByteAddressBuffer O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint na, sa, nb, no, np, sp;
    A.GetDimensions(na, sa);
    B.GetDimensions(nb);
    O.GetDimensions(no);
    P.GetDimensions(np, sp);
    uint k = min(i, na - 1);
    uint v = A[k].b.y + A[na - 1].a.x + A[min(i * 3u, na - 1)].e.w;
    if (i >= na) v ^= 0x5a5a5a5au;  // per-thread comparison with the count
    O.Store(i * 4, v ^ na * 7 ^ sa * 11 ^ nb * 13 ^ no * 17 ^ np * 19 ^ sp * 23 ^ B[min(i, nb - 1)]);
    P[min(i ^ 1u, np - 1)] = na + nb * 3u + no * 5u + (float)na * 0.5f;
}
