// own test program: UNORM/SNORM -> float as the translation converts tbuffer_load_format_* from raw buffers
// (xl_unorm_f / xl_snorm_f, copied from emit_hlsl.cpp's prelude) against the host's typed view of the same bits.
// run.cmd compiles it twice: -DREF (t1 a typed view, the GPU's conversion) and without (t0 the same bits, raw).
// -DW=8|16|10 channel width, -DS=0|1 signed
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
#ifdef REF
Buffer<float4> T : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
#else
// the bench binds the program under test with the signature derived for translations (spaces 100 / 101)
StructuredBuffer<uint> A : register(t0, space100);
RWStructuredBuffer<uint> O : register(u0, space101);
RWStructuredBuffer<uint> P : register(u1, space101);
#endif
float xl_unorm_f(uint x, uint n) {
    uint mx = (1u << n) - 1u;
    if (x >= mx) return 1.0;
    if (x == 0u) return 0.0;
    uint reps = 64u / n, tail = 64u - n * reps;
    uint64_t p = 0;
    for (uint k = 0u; k < reps; k++) p |= (uint64_t)x << (n * k);
    if (tail != 0u) p = (p << tail) | (uint64_t)(x >> (n - tail));
    uint hi = (uint)(p >> 32), lz = hi != 0u ? 31u - firstbithigh(hi) : 63u - firstbithigh((uint)p);
    uint64_t v = p << lz;
    uint mant = (uint)(v >> 40) + (uint)((v >> 39) & 1u);
    return asfloat(((126u - lz) << 23) + mant - 0x800000u);
}
float xl_snorm_f(uint x, uint n) {
    int c = (int)x;
    int mx = (int)(1u << (n - 1u)) - 1;
    if (c <= -mx) return -1.0;
    float a = xl_unorm_f((uint)abs(c), n - 1u);
    return c < 0 ? -a : a;
}
#ifdef REF
[RootSignature(RS)]
#endif
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
#if W == 16
    uint e = i >> 1, c = i & 1, sh = c * 16, w = 16;
#elif W == 10
    uint e = i >> 2, c = i & 3, sh = c * 10, w = c == 3 ? 2 : 10;
#else
    uint e = i >> 2, c = i & 3, sh = c * 8, w = 8;
#endif
#ifdef REF
    float4 t = T[e];
    O[i] = asuint(c == 0 ? t.x : c == 1 ? t.y : c == 2 ? t.z : t.w);
#else
    uint x = (A[e] >> sh) & ((1u << w) - 1u);
#if S
    x = (uint)((int)(x << (32 - w)) >> (32 - w));
    O[i] = asuint(xl_snorm_f(x, w));
#else
    O[i] = asuint(xl_unorm_f(x, w));
#endif
#endif
    P[i] = 0;
}
