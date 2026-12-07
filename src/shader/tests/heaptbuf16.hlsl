// own test program (translator 74): tbuffer_load_format_xy 16_16_SNORM at a register byte offset through a heap
// descriptor carrying the ACO cook's raw edit (stride 0, NUM_RECORDS times the stride, OOB_SELECT 3), the title's
// form: a waterfall loop over a non-uniform heap index (t0 or t1 by lane). The cook writes Load2 of a ByteAddressBuffer
// so; the checked patches turn that buffer_load_dwordx2 into the title's tbuffer_load_format_xy (same registers and
// offset). Offline, no record names the heap view's kind (the title's case); native, the record says raw. The host reads the dword raw and converts both halves as
// the ISA says (SNORM16: max(c / 32767, -1), correctly rounded). Offsets run past the 16 KiB view: those elements
// read 0 (the console checks offset + 4 > NUM_RECORDS bytes; the host view is the same bytes).
// target cs_6_6
// console -D__XBOX_ENABLE_WAVE32=1
// dispatch 32 1 1
// gpu --raw t0,t1,u0
// patch-native 88:E0341000:E8C11000
// patch-offline a8:E0341000:E8C11000
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b1), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b1) { uint k0, k1; };
RWByteAddressBuffer O : register(u0);
#ifdef XL_HOST
float snorm16(uint h) {
    int c = (int)(h << 16) >> 16;
    return c == -32768 ? -1.0f : (float)((double)c / 32767.0);
}
#endif
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex(1u + (id & 1u))];
    uint off = (id * 12u + k0 * 4u) & 0x7ffcu;
#ifdef XL_HOST
    uint w = b.Load(off);
    uint2 v = uint2(asuint(snorm16(w & 0xffffu)), asuint(snorm16(w >> 16)));
#else
    uint2 v = b.Load2(off);
#endif
    O.Store2(id * 8u, v);
}
