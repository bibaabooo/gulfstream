// own test program: image atomics on a 2D UAV texture (RWTexture2D<uint>, the bench's 64 x 64 R32_UINT texture, every
// texel 0xdeadbeef at the start). Threads 0..2047 run every 32-bit form with the old value returned on a texel of their
// own (deterministic); every thread then runs the title's form, image_atomic_umin without a returned value, and umax,
// add, or, xor on texels shared with other threads (one form per region, so the result does not depend on the order).
// gpu --tex2d
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWTexture2D<uint> U : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, a = A[i], b = B[i];
    uint r = 0;
    if (i < 2048) {
        uint2 c = uint2(i & 63, i >> 6);
        uint o0, o1, o2, o3, o4, o5, o6, o7, o8, o9;
        InterlockedMin(U[c], b, o0);
        InterlockedMax(U[c], a, o1);
        InterlockedAdd(U[c], b, o2);
        InterlockedAdd(U[c], 0u - a, o3);
        InterlockedAnd(U[c], b | 0x0f0f0f0fu, o4);
        InterlockedOr(U[c], a << 3, o5);
        InterlockedXor(U[c], b, o6);
        InterlockedExchange(U[c], a ^ b, o7);
        InterlockedCompareExchange(U[c], a ^ b, b + 1u, o8);  // succeeds
        InterlockedCompareExchange(U[c], a, 7u, o9);          // fails (unless a ^ b == a)
        r = o0 ^ (o1 * 3u) ^ (o2 * 5u) ^ (o3 * 7u) ^ (o4 * 11u) ^ (o5 * 13u) ^ (o6 * 17u) ^ (o7 * 19u) ^ (o8 * 23u) ^ (o9 * 29u);
    }
    // shared texels, one form per region (rows 32..63): umin without a returned value (the title's form), umax, add, or, xor
    uint t = 2048u + (a % 400u);
    InterlockedMin(U[uint2(t & 63, t >> 6)], b);
    t = 2448u + (b % 400u);
    InterlockedMax(U[uint2(t & 63, t >> 6)], a);
    t = 2848u + (a % 400u);
    InterlockedAdd(U[uint2(t & 63, t >> 6)], b);
    t = 3248u + (b % 400u);
    InterlockedOr(U[uint2(t & 63, t >> 6)], 1u << (a & 31));
    t = 3648u + (a % 448u);
    InterlockedXor(U[uint2(t & 63, t >> 6)], b);
    O[i] = r;
}
