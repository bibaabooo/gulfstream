// console -enable-16bit-types
// target cs_6_6
// gpu --tex2d64
// own test program: 64-bit image atomics on a 2D UAV texture (RWTexture2D<uint64_t>, the bench's 32 x 64 R32G32_UINT
// texture, every dword 0xdeadbeef at the start; the console compilers make image_atomic_* with dmask 0x3, cmpswap 0xf).
// Threads 0..1023 run every form with the old value returned on a texel of their own (rows 0..31, deterministic); the
// umax among them takes uint16_t2 coordinates, which the ACO cook turns into the a16 form with glc. Every thread then
// runs the title's form, umax without a returned value at uint16_t2 coordinates (a16 in the ACO cook: the visibility
// buffer write of the title's pixel programs), and umin, add, and, or, xor on texels shared with other threads (rows
// 32..63, one form per region, so the result does not depend on the order). The high dwords of the values are small
// so that many comparisons are decided by the low dword.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWTexture2D<uint64_t> U : register(u1);
uint fold(uint64_t v) { return (uint)v * 0x9e3779b9u ^ (uint)(v >> 32); }
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, a = A[i], b = B[i];
    uint64_t va = (uint64_t)(a & 3u) << 32 | b, vb = (uint64_t)(b >> 30) << 32 | (a * 0x01000193u);
    uint r = 0;
    if (i < 1024) {
        uint2 c = uint2(i & 31, i >> 5);
        uint16_t2 c16 = uint16_t2((uint16_t)i, (uint16_t)(i >> 5)) & uint16_t2(31, 31);  // (packed: a16 in the ACO cook)
        uint64_t o0, o1, o2, o3, o4, o5, o6, o7, o8, o9;
        InterlockedMin(U[c], vb, o0);
        InterlockedMax(U[c16], va, o1);
        InterlockedAdd(U[c], vb, o2);
        InterlockedAnd(U[c], va | 0x0f0f0f0f0f0f0f0full, o3);
        InterlockedOr(U[c], vb << 3, o4);
        InterlockedXor(U[c], va, o5);
        InterlockedExchange(U[c], va ^ vb, o6);
        InterlockedCompareExchange(U[c], va ^ vb, vb + 1ull, o7);  // succeeds
        InterlockedCompareExchange(U[c], va, 7ull, o8);           // fails (unless vb == 0)
        InterlockedCompareExchange(U[c], vb + 1ull ^ 0x100000000ull, 9ull, o9);  // fails: only the high dword differs
        r = fold(o0) ^ fold(o1) * 3u ^ fold(o2) * 5u ^ fold(o3) * 7u ^ fold(o4) * 11u ^ fold(o5) * 13u ^ fold(o6) * 17u ^
            fold(o7) * 19u ^ fold(o8) * 23u ^ fold(o9) * 29u;
    }
    // shared texels, one form per region (rows 32..63, 1024 texels): the title's umax without a returned value at 16-bit
    // coordinates, then umin, add, and, or, xor
    uint t = 1024u + (a % 320u);
    InterlockedMax(U[uint16_t2((uint16_t)t, (uint16_t)(t >> 5)) & uint16_t2(31, 63)], va);
    t = 1344u + (b % 192u);
    InterlockedMin(U[uint2(t & 31, t >> 5)], vb);
    t = 1536u + (a % 128u);
    InterlockedAdd(U[uint2(t & 31, t >> 5)], vb);
    t = 1664u + (b % 128u);
    InterlockedAnd(U[uint2(t & 31, t >> 5)], ~(1ull << (a & 63)));
    t = 1792u + (a % 128u);
    InterlockedOr(U[uint2(t & 31, t >> 5)], 1ull << (b & 63));
    t = 1920u + (b % 128u);
    InterlockedXor(U[uint2(t & 31, t >> 5)], va);
    O[i] = r;
}
