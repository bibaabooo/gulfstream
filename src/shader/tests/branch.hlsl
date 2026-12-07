// own test program 2: a data-dependent branch, integer and float arithmetic, a constant buffer
#define RS "CBV(b0), DescriptorTable(SRV(t0)), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer C : register(b0) { uint bias; float scale; uint limit; uint pad; };
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<float> F : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint a = A[id.x];
    uint r;
    if (a > limit) {
        r = a * 7 + bias;
        F[id.x] = sqrt((float)a) * scale + 0.5;
    } else {
        r = (a ^ (a >> 3)) & 0xff;
        F[id.x] = (float)(int)(a - 100) / 3.0;
    }
    O[id.x] = r;
}
