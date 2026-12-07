// own test program: output modifiers (VOP3 omod: result times 2, 4 or 0.5, applied before the clamp)
// The console compiler contracts a * b + c into one v_fma; the host compiler does not (measured: 353 of 4096 values
// differ by an ulp), so the source spells the contraction as mad() wherever a product meets a sum, which the host
// executes fused (equal to a double-precision fma on all 4096 values, xl-scratch\shader4\om).
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    float a = (float)A[i] / 1024.0 - 0.7, b = (float)(B[i] & 0xffff) / 65536.0;
    float x = (a + b) * 2.0, y = saturate(mad(a, b, 0.25) * 4.0), z = (a - b) * 0.5, w = saturate(mad(a, b, a) * 0.5);
    float v = (b - a) * 4.0, s = saturate((a + b) * 2.0);
    O[i] = asuint(x) ^ asuint(y) * 3 ^ asuint(v) * 7;
    P[i] = asuint(z) + asuint(w) * 5 + asuint(s) * 11;
}
