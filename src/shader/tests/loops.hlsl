// own test program 6: loops. One whose trip count differs per thread, one with a bound from a constant buffer
// and an early exit per thread.
#define RS "CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer C : register(b0) { uint bias; float scale; uint limit; uint width; };
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint a = A[i];
    uint n = a & 31;
    uint x = B[i] | 1;
    uint steps = 0;
    while (x != 1 && steps < n) {
        x = (x & 1) ? 3 * x + 1 : x >> 1;
        steps++;
    }
    uint acc = 0;
    uint bound = (bias & 7) + 3;
    for (uint k = 0; k < bound; k++) {
        acc += A[(i + k) & 4095];
        if (acc > limit * 2) break;
    }
    O[i] = x ^ (steps << 24);
    F[i] = acc;
}
