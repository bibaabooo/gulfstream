// Two independent predicates. The patches move the second compare and its users to vcc_hi.
// console -D__XBOX_ENABLE_WAVE32=1
// patch-native 7c:D4C20000:D4C2006B,90:00010000:0001006B,a4:00020906:01AE0906
// patch-offline d8:D488001E:D488006B,e4:871F7E1E:871F7E6B,148:007A0704:01AE0704
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> F : register(u1);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint a = A[id.x], b = B[id.x];
    bool p = (a & 4u) != 0, q = (b & 2u) != 0;
#ifdef XL_HOST
    uint c = 0, d = 0;
    for (uint j = id.x & ~31u; j < id.x; j++) {
        c += (A[j] & 4u) != 0;
        d += (B[j] & 2u) != 0;
    }
#else
    uint c = WavePrefixCountBits(p), d = WavePrefixCountBits(q);
#endif
    O[id.x] = d * 64 + c + (p ? a : b);
    F[id.x] = q ? c + a : d + b;
}
