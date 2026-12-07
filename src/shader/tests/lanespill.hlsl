// own test program: more wave-uniform values live across a uniform loop than there are scalar registers, so the
// compiler of the SDK spills scalar registers into lanes of a vector register (v_writelane_b32 / v_readlane_b32 with a
// constant lane, the title's form: 489 pipelines were refused for it). Lane masks of a divergent branch inside the
// loop and descriptors of several resources are live across the loop too. The translation keeps each (register,
// lane) as a scalar register of its own (lower.cpp, spill_move).
// gpu --typed 1 42
#define RS "CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer C : register(b0) { uint4 c[64]; };
StructuredBuffer<uint> A : register(t0);
Buffer<uint> T : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
#define N 100
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint acc[N];
    [unroll] for (uint k = 0; k < N; k++) acc[k] = c[k % 64][k / 64] ^ (k * 0x9e3779b9u);
    uint v = A[i];
    uint n = (c[0].x & 7u) + 2u;
    for (uint it = 0; it < n; it++) {
        [unroll] for (uint k = 0; k < N; k++) acc[k] = acc[k] * 3u + c[(k + it) % 64][(k + 1) % 4] + acc[(k + 7) % N];
        if ((v >> (it & 31)) & 1u) v = v * 5u + T[(v + it) & 4095u];
        else v ^= acc[3] + it;
    }
    uint s = 0;
    [unroll] for (uint k = 0; k < N; k++) s += acc[k] * (i + k);
    O[i] = s ^ v;
    P[i] = v + acc[1];
}
