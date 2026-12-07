// own test program 9: a root signature larger than the user SGPRs: the root arguments from user dword 16 on are
// in memory and the program loads them through s[0:1] (root constants and root descriptors among them)
#define RS "RootConstants(num32BitConstants=8, b1), CBV(b0), SRV(t0), SRV(t1), UAV(u0), UAV(u1), RootConstants(num32BitConstants=6, b2)"
cbuffer C : register(b0) { uint bias; uint scale; uint limit; uint width; };
cbuffer K : register(b1) { uint k0, k1, k2, k3, k4, k5, k6, k7; };
cbuffer L : register(b2) { uint l0, l1, l2, l3, l4, l5; };
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    O[id.x] = A[id.x] * k1 + B[id.x] + l5 + bias;
    P[id.x] = (id.x * l2) ^ k7 ^ (l0 << 3) + scale;
}
