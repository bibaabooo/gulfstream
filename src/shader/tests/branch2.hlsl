// dispatch 8 8 1
// own test program 3: as 2, with the constants in a descriptor table and a 2D dispatch
#define RS "DescriptorTable(CBV(b0), SRV(t0), UAV(u0, numDescriptors=2))"
cbuffer C : register(b0) { uint bias; float scale; uint limit; uint width; };
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<float> F : register(u1);
[RootSignature(RS)]
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.y * width + id.x;
    uint a = A[i];
    uint r = 0;
    if (a > limit) {
        r = a * 7 + bias;
        if ((a & 1) != 0) r = r ^ 0x55aa55aa;
    } else if (a < 16) {
        r = (a ^ (a >> 3)) & 0xff;
    }
    F[i] = min(max((float)a * scale, 1.5), 1000.0) - floor((float)r * 0.001);
    O[i] = r + (uint)(int)(-(float)a);
}
