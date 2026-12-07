// own test program: 16-bit arithmetic (packed: v_pk_*), conversions to and from half (v_cvt_pkrtz, f32tof16,
// f16tof32), 16-bit integers; outputs are the packed bits, so every rounding shows
// console -enable-16bit-types
// target cs_6_2
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
// HLSL's f32tof16 is compiled differently by the console's two compilers: the container compiler emits
// v_cvt_f16_f32 (to nearest even, too large gives infinity), the ACO cooker v_cvt_pkrtz_f16_f32 (toward zero,
// saturating, as the host's f32tof16). The test converts with half casts, which all compile to round to nearest.
uint h16(float f) { return (uint)asuint16((half)f); }
uint pk(half2 v) { return (uint)asuint16(v.x) | ((uint)asuint16(v.y) << 16); }
uint pku(uint16_t2 v) { return (uint)v.x | ((uint)v.y << 16); }
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    half2 x = half2((half)((float)A[i] * 0.01), (half)((float)B[i] * 0.02 - 3.0));
    half2 y = half2((half)((float)B[i] * 0.005), (half)((float)A[i] * 0.03 + 1.0));
    half2 s = x + y, m = x * y, mn = min(x, y), mx = max(x, y);
    uint16_t2 u = uint16_t2(A[i], B[i] * 7u), v = uint16_t2(B[i] + 3u, A[i] ^ 0x5555u);
    int16_t2 si = int16_t2(u) - int16_t2(v);
    uint r = pk(s) ^ (pk(m) * 3u) ^ (pk(mn) << 1) ^ (pk(mx) >> 1);
    r += pku(u + v) ^ pku(u * v) ^ pku(u << 3) ^ pku(max(u, v)) ^ pku(min(u, v));
    r ^= (uint)asuint16(si.x) | ((uint)asuint16(max(si, int16_t2(-5, 7)).y) << 16);
    O[i] = r;
    // 32-bit floats to halves and back (round to nearest even), and the bits of a half widened
    float f = (float)A[i] * 0.37 - (float)B[i] * 1.5;
    P[i] = (h16(f) | (h16(f * 3.1) << 16)) ^ asuint(f16tof32(B[i] * 77u));
}
