// console -enable-16bit-types
// target cs_6_2
// dispatch 8 1 1
// own test program: buffer atomics (raw and structured: add, sub, min/max signed and unsigned, and, or, xor,
// exchange, compare-exchange, with and without the old value) and 8/16-bit buffer loads and stores. Results that
// depend on the order of the lanes are not written: the outputs are the final memory and order-free sums.
// (translator 118: O has only SIGNED min/max, declared RWStructuredBuffer<int>; P only unsigned. One buffer with both is
// refused by name, gate M3, shader_test; before 118 O's max was unsigned.)
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
ByteAddressBuffer A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWByteAddressBuffer O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, a = A.Load(i * 4), b = B[i];
    uint cell = (i * 7) % 512;      // several lanes meet in a cell
    O.InterlockedAdd(cell * 4, a & 0xff);
    O.InterlockedMax(2048 + (i % 64) * 4, (int)b);
    O.InterlockedMin(2304 + (i % 64) * 4, (int)(a - 1000));
    O.InterlockedOr(2560 + (i % 32) * 4, 1u << (i & 31));
    O.InterlockedXor(2688 + (i % 16) * 4, b);
    uint old;
    O.InterlockedAdd(3072 + (i % 8) * 4, 1, old);   // old values: their sum over the group does not depend on the order
    InterlockedAdd(P[4000], old);
    O.InterlockedCompareStore(3200 + i * 4, 0, a);  // own cells: no race
    InterlockedMax(P[i % 128], a);
    InterlockedAnd(P[256 + i % 64], ~(1u << (b & 31)));
    uint prev;
    InterlockedExchange(P[512 + i], b, prev);
    InterlockedCompareExchange(P[1024 + i], 0, a ^ prev, prev);
    // 16-bit loads (halves of A) and a 16-bit store into the cell's own dword
    uint lo = A.Load<uint16_t>(i * 2 + 2), by = A.Load<uint16_t>(i * 6 + 4) & 0xff;
    O.Store<uint16_t>(6000 + i * 2, (uint16_t)(lo + by));
}
