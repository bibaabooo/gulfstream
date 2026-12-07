// console -D__XBOX_ENABLE_WAVE32=1
// dispatch 32 1 1
// gpu --stride 0 16
// After the buffer descriptor loads, save the parity of the thread-group ID from SCC
// in v2 lane zero. Clear SCC before restoring the slot and using its saved value.
// patch-native 18:BFA00003:BE860305,40:8104C10A:87068106,44:26020004:D7610002,48:93048D0A:000100FD,4c:E0302008:87078080,50:80020101:D7600007,54:BF8C3F70:00010102,58:3A020204:93079F07,5c:3A0202FF:E0302008,60:000001F0:80020100,64:E0702000:BF8C3F70,68:80000100:3A020207,6c:BF810000:E0702000,70:BF9F0000:80000100,74:BF9F0000:BF810000
// patch-offline 50:8010C10E:87108105,54:9391FF0D:D7610002,58:000E0010:000100FD,5c:BE93030E:87118080,60:26020010:D7600011,64:84918111:00010102,68:870FFF0F:93119F11,6c:CFFFFFFF:E0302008,70:9312110E:80030100,74:880FFF0F:BF8C3F70,78:30000000:3A020211,7c:870DFF0D:E0702000,80:C000FFFF:80020100,84:34020284:BF810000
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint4> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
#ifdef XL_HOST
    O[id.x] = A[id.x].z ^ (((id.x >> 5u) & 1u) * 31u);
#else
    uint count, stride;
    A.GetDimensions(count, stride);
    uint val = A[min(id.x, count - 1)].z;
    O[id.x] = val ^ count * 13u ^ stride * 31u;
#endif
}
