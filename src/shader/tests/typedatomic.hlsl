// target cs_6_0
// dispatch 8 1 1
// gpu --typed-uav 0 42
// own test program (translator 123, chain2): atomics on a TYPED R32_UINT buffer view that the code also reads with
// buffer_load_format_x, as the title's light-list appends do (d586aa93ebdfbdcf: the limit at element 15, a slot from
// element 20 by buffer_atomic_add glc). The translation declares RWBuffer<uint> and skips an atomic past the view's
// element count with the old value 0 (the console past NUM_RECORDS); the reference is the host's own typed atomics.
// Outputs are order-free: final memory, a histogram of old values and own cells.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0, numDescriptors=2))"
ByteAddressBuffer A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWBuffer<uint> C : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x, a = A.Load(i * 4), b = B[i];
    uint limit = C[15] & 511;                    // buffer_load_format_x of the counter view
    if (i < limit) {
        uint slot;
        InterlockedAdd(C[20 + (i & 1)], 1, slot);  // the old values: their sum does not depend on the order
        InterlockedAdd(P[2 + (slot & 63)], 1);   // a histogram of the old values: order-free
    }
    InterlockedMax(C[100 + (i % 32)], a);
    InterlockedMin(C[140 + (i % 16)], b);
    InterlockedOr(C[160 + (i % 8)], 1u << (b & 31));
    InterlockedAnd(C[170 + (i % 8)], ~(1u << (a & 31)));
    InterlockedXor(C[180 + (i % 4)], a ^ b);
    uint cur = C[300 + i], prev;                 // own cells: no race
    InterlockedCompareExchange(C[300 + i], cur, a + b, prev);
    P[8 + i] = prev ^ cur;                       // 0 when the old value is the one loaded
    uint outside;
    InterlockedAdd(C[4096 + i * 3], 5, outside); // past the view (4,096 elements): nothing written, 0 returned
    P[1200 + i] = outside;
    uint was;
    InterlockedExchange(C[1000 + i], b, was);    // own cells: the old value is the cell's own
    P[600 + i] = was;
}
