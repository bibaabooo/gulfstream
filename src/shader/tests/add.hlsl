// own test program 1: out[i] = a[i] + b[i] * 3 + i
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    O[id.x] = A[id.x] + B[id.x] * 3 + id.x;
}
