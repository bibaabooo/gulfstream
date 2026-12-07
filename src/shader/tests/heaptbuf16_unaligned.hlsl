// own test program (translator 74): the heaptbuf16 form with an offline byte offset that is only proven even. The
// checked patches shift the aligned dword index left by 1 instead of 2 and turn the ACO load into the title's
// tbuffer_load_format_xy 16_16_SNORM through the raw-edited heap descriptor; formatted accesses must be element-aligned
// (8.1.7), so the translator must refuse it by name. The native program stays the raw Load2 both compilers run.
// offline refused tbuffer_load_format_xy at a byte offset through a heap descriptor not proven a multiple of 4
// target cs_6_6
// console -D__XBOX_ENABLE_WAVE32=1
// gpu --raw t0,t1,u0
// patch-offline 58:34020282:34020281,a8:E0341000:E8C11000
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b1), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b1) { uint k0, k1; };
RWByteAddressBuffer O : register(u0);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex(1u + (id & 1u))];
    O.Store2(id * 8u, b.Load2((id * 12u + k0 * 4u) & 0x7ffcu));
}
