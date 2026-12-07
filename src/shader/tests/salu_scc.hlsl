// own test program: scalar ALU condition code (SCC) across 64-bit carry/borrow chains (s_add_u32 + s_addc_u32,
// s_sub_u32 + s_subb_u32), uniform comparisons, min/max, shifts, bit ops, and conditional selects interleaved with
// structured-buffer reads (in the ACO cook, descriptor edits such as s_mul_i32 must not clobber SCC).
// target cs_6_2
#define RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer K : register(b0) { uint k0, k1, k2, k3; };
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID)
{
    uint i = id.x;
    uint g = gid.x;
    // Uniform 64-bit add and sub with runtime low/high dwords so carry/borrow happens for half the groups.
    uint alo = (k0 << 20) + (g << 26);
    uint blo = (k1 << 20) + 0x80000000u;
    uint64_t a64 = ((uint64_t)(k0 + g * 3u) << 32) | (uint64_t)alo;
    uint64_t b64 = ((uint64_t)(k1 ^ g) << 32) | (uint64_t)blo;
    uint64_t sum = a64 + b64;
    uint clo = (k2 << 16) + (g << 26);
    uint dlo = (k3 << 16) + 0x80000000u;
    uint64_t c64 = ((uint64_t)(k2 + g * 5u) << 32) | (uint64_t)clo;
    uint64_t d64 = ((uint64_t)(k3 + 1u) << 32) | (uint64_t)dlo;
    uint64_t dif = c64 - d64;
    // Uniform SALU loop touching SCC via min/max, shifts, bit ops, and cselect interleaved with buffer loads.
    uint u = k0 ^ (g * 0x9e3779b9u);
    uint v = k1 + g * 17u;
    uint acc = 0u;
    [loop] for (uint s = 0u; s < 8u; s++) {
        uint mn = min(u, v);
        uint mx = max(u, v);
        uint sel = (u < v) ? (mn + (s << 3)) : (mx ^ (k2 + s));
        u = ((u << 5) | (u >> 27)) ^ sel;
        v = (v - mn) + ((s & 1u) != 0u ? k3 : k1);
        acc = (acc * 3u) ^ A[(i + (u & 15u)) & 4095u] ^ sel;
    }
    uint bval = B[i];
    uint s1 = (uint)sum ^ (uint)(sum >> 32);
    uint d1 = (uint)dif ^ (uint)(dif >> 32);
    O[i] = acc ^ s1 ^ (bval + (g < 32u ? (uint)sum : (uint)(sum >> 32)));
    P[i] = d1 ^ (bval * 3u) ^ ((int)u < (int)v ? u : v);
}
