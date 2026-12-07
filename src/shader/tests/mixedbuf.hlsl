// own test program: one typed buffer of integers (an R32_UINT view on the bench) whose values the code uses both as
// integers (index arithmetic) and, through asfloat, as floats (the title's vertex programs read index and position data
// from one Buffer<uint4> so). The translation declares it uint: every float use reads the loaded integers' bits, as on
// the console. Compiled for the console with -Gis: otherwise the console compiler assumes no NaN and inverts the
// float compares, and the bench's random bits hold NaNs. The product's operand is a normal float (no denormal or zero
// sign to differ). Translator 16 refused this program.
// console -Gis
// gpu --typed 1 42
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
Buffer<uint> T : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    uint a = asfloat(T[i]) < 1.0 ? 3u : (asfloat(T[i ^ 1u]) >= -2.0 ? 5u : 9u);  // float uses (compares: NaN gives false)
    uint j = (T[i ^ 7u] + i * 3u) % 4096u;                      // integer uses
    uint k = T[j] - A[i];
    float b = asfloat(T[(k + 5u) % 4096u] & 0x807fffffu | 0x3f800000u) * (float)a;  // normal: no NaN, denormal or zero
    O[i] = asuint(b) ^ k;
    P[i] = a * 3u + j;
}
