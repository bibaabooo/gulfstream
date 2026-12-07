// target cs_6_6
// console -D__XBOX_ENABLE_WAVE32=1
// gpu --raw t0,t1
// The offline cook emits the carry and 64-bit base pair. In the container, replace the
// register-offset load with the same pattern. The low word aliases the selected byte offset,
// and the load overwrites both address dwords. Keep the wait before the first buffer use.
// patch-native 78:F4080106:8004040C,7c:08000000:8005FD80,80:BF8CC07F:F4080102,84:BF800000:FA000000,88:BF800000:BF8CC07F
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
ByteAddressBuffer Indices : register(t0);
RWStructuredBuffer<uint> Out : register(u0);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint idx = (Indices.Load(id.x * 4u) & 1u) + 1u;
    ByteAddressBuffer data = ResourceDescriptorHeap[NonUniformResourceIndex(idx)];
    Out[id.x] = data.Load((id.x ^ 19u) * 4u);
}
