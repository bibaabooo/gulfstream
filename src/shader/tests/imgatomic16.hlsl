// console -enable-16bit-types
// target cs_6_6
// gpu --tex2d
// own test program: 32-bit image atomics at 16-bit coordinates (a16; one title pixel program has umax so) on the bench's
// 64 x 64 R32_UINT texture. The coordinates are packed uint16_t2 vectors, which the ACO cook passes as one register
// (x in bits 15:0, y in 31:16); the SDK compiler widens them (the pair run is the 32-bit form). Threads 0..2047: umin
// and umax with the old value on a texel of their own; every thread: umax without a returned value on shared texels
// (rows 32..63).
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
        uint16_t2 c = uint16_t2((uint16_t)i, (uint16_t)(i >> 6)) & uint16_t2(63, 63);
        uint o0, o1;
        InterlockedMin(U[c], b, o0);
        InterlockedMax(U[c], a * 0x01000193u, o1);
        r = o0 ^ o1 * 3u;
    }
    uint t = 2048u + (a % 2048u);
    InterlockedMax(U[uint16_t2((uint16_t)t, (uint16_t)(t >> 6)) & uint16_t2(63, 63)], b);
    O[i] = r;
}
