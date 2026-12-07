// own test program: scalar 64-bit arithmetic on uniform values (s_add_u32/s_addc_u32, s_sub_u32/s_subb_u32, 64-bit
// field extraction and shifts, scalar selects), mixed into per-lane results
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID)
{
    uint i = id.x;
    uint k = g.x * 3 + 1;
    uint64_t ua = ((uint64_t)A[k] << 32) | A[k + 1], ub = ((uint64_t)B[k] << 29) | B[k + 2];
    uint64_t s = ua + ub, d = ua - ub * 5;
    uint64_t f = (s >> (A[k] & 31)) & ((1ull << ((B[k] & 15) + 20)) - 1);
    int64_t sf = (int64_t)(d << 7) >> 19;
    uint sel = (s > d) ? (uint)(s >> 32) : (uint)d;
    O[i] = (uint)s ^ (uint)(s >> 32) ^ (uint)f ^ (uint)(f >> 32) ^ A[i];
    P[i] = (uint)d + (uint)(d >> 32) * 7 + (uint)sf + (uint)(sf >> 32) + sel + B[i];
}
