// own test program: 64-bit integer arithmetic (carry chains: v_add_co_u32 / v_addc_co_u32, v_sub_co_u32 /
// v_subb_co_u32), also under a branch, so that the carry masks of the wave model are tested with partial EXEC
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
    uint64_t a = ((uint64_t)A[i] << 32) | (A[i] * 2654435761u), b = ((uint64_t)B[i] << 20) | (B[i] * 40503u);
    uint64_t s = a + b, d = a - b * 3;
    if ((A[i] & 3) == 1) s += 0xffffffffull + d;
    if (B[i] > 700) d -= s;
    O[i] = (uint)s ^ (uint)(s >> 32);
    P[i] = (uint)d + (uint)(d >> 32) * 7;
}
