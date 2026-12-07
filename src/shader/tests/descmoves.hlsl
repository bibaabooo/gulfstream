// console -D__XBOX_ENABLE_WAVE32=1
// dispatch 32 1 1
// gpu --stride 0 16
// Both cooks load the same SRV and UAV. Replace the arithmetic and access sequence after the loads.
// Park the SRV's word2:word3 pair in VCC, mask word2 in VCC_LO, and swap the opaque base-address
// word with 13 using three XORs and a scheduling nop. The final SCC selects 31. Put the address
// word back before loading and return the loaded value XOR the masked count XOR the SCC selection.
// patch-native 40:8104C10A:BEEA040A,44:26020004:876AFF6A,48:93048D0A:00003FFF,4c:E0302008:BE84038D,50:80020101:89080408,54:BF8C3F70:BF800000,58:3A020204:89040408,5c:3A0202FF:89080408,60:000001F0:8507809F,64:E0702000:BE880304,68:80000100:E0302008,6c:BF810000:80020100,70:BF9F0000:BF8C3F70,74:BF9F0000:D5780001,78:BF9F0000:001CD501,7c:BF9F0000:E0702000,80:BF9F0000:80000100,84:BF9F0000:BF810000
// patch-offline 50:8010C10E:BEEA040E,54:9391FF0D:876AFF6A,58:000E0010:00003FFF,5c:BE93030E:BE90038D,60:26020010:890C100C,64:84918111:BF800000,68:870FFF0F:8910100C,6c:CFFFFFFF:890C100C,70:9312110E:8511809F,74:880FFF0F:BE8C0310,78:30000000:E0302008,7c:870DFF0D:80030100,80:C000FFFF:BF8C3F70,84:34020284:D5780001,88:BE8E0312:0044D501,8c:E0301008:E0702000,90:80030101:80020100,94:34000082:BF810000
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint4> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint count, stride;
    A.GetDimensions(count, stride);
#ifdef XL_HOST
    O[id.x] = A[id.x].z ^ (count & 0x3fffu) ^ 31u;
#else
    uint val = A[min(id.x, count - 1)].z;
    O[id.x] = val ^ count * 13u ^ stride * 31u;
#endif
}
