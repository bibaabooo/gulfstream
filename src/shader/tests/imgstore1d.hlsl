// dispatch 4 1 1
// gpu --tex1d
// own test program (translator 52): image_store to a 1D image (RWTexture1D<uint4>, dmask 0xf), as the title's offline
// compute programs store; every thread writes its own texel (3 * id + 5 modulo 1024: no two threads share one).
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWTexture1D<uint4> T : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint a = A[id.x];
    uint x = (id.x * 3u + 5u) & 1023u;
    if ((a & 7u) != 3u) T[x] = uint4(a, a * 3u + 1u, ~a, id.x);
    O[id.x] = a ^ 0x13579bdfu;
}
