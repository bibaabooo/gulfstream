// The kernel of `xstest --d16` (xstest_d16.cpp), compiled by the console compiler (cs_6_2, 16-bit types): every thread
// copies the low 16 bits of a word it reads from a raw buffer into a typed 16-bit UAV. The code shows no channel type
// for the stored bits (no arithmetic on them), so the translation stores them through RWBuffer<uint> and the device
// module must prove a scalar UINT view at every dispatch (translator Binding::d16_uint_view). Both ranges are
// DESCRIPTORS_VOLATILE, as in every root signature of the title.
#define RS "DescriptorTable(UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE), SRV(t0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE))"
#if !D16_TYPED_ATOMIC
RWBuffer<uint16_t> out16 : register(u0);
ByteAddressBuffer words : register(t0);
[RootSignature(RS)]
[numthreads(64, 1, 1)] void d16_cs(uint3 id : SV_DispatchThreadID) {
#if D16_WRONG_HALF
    out16[id.x] = (uint16_t)(words.Load(id.x * 4) >> 16);
#else
    out16[id.x] = (uint16_t)words.Load(id.x * 4);
#endif
}
[RootSignature(RS)]
[numthreads(64, 1, 1)] void d16_byte_cs(uint3 id : SV_DispatchThreadID) {
    out16[id.x] = (uint16_t)D16_BYTE_VALUE;
}
#else
// Case 9 (translator 123, typed buffer atomics: Binding::d16_uint_view D16UintR32): a typed R32_UINT counter view read
// with buffer_load_format_x and changed with buffer_atomic_* (idxen), as the title's light-list appends
// (d586aa93ebdfbdcf, d1fe63afa0bf6daf, 10f6cf27fb2ac4f8). Lanes below counts[15] take a slot from counts[20] (the old
// value: a permutation of 0 .. limit-1, each slot gets exactly one add of the lane's id + 1), raise counts[21] to their
// id, and add 7 past the view's 64 elements, summing the old values that returns into counts[22] (the console: past
// NUM_RECORDS nothing is written and the old value is 0). D16_ATOMIC_STEP=2 is the mutation: slots and count change.
RWBuffer<uint> counts : register(u0);
[RootSignature(RS)]
[numthreads(64, 1, 1)] void typed_atomic_cs(uint3 id : SV_DispatchThreadID) {
    if (id.x >= counts[15]) return;
    uint slot, outside;
    InterlockedAdd(counts[20], D16_ATOMIC_STEP, slot);
    InterlockedAdd(counts[32 + slot], id.x + 1);
    InterlockedMax(counts[21], id.x);
    InterlockedAdd(counts[64 + id.x * 3], 7, outside);
    InterlockedAdd(counts[22], outside);
}
#endif
