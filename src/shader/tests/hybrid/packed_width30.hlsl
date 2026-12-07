#define RS "DescriptorTable(SRV(t0,numDescriptors=2),UAV(u0,numDescriptors=2))"
StructuredBuffer<uint> input_data : register(t0);
RWBuffer<uint4> packed_rows : register(u0);
RWStructuredBuffer<uint> observed : register(u1);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_GroupThreadID) {
    uint row = tid.y, col = tid.x;
    uint element = (30u * row + 4u * col) >> 2;
    // The first packed element of each odd row is also the last element of the preceding even row.
    if ((row & 1u) && col == 0u) {
        uint x = 1u + (input_data[row] & 0xffu);
        packed_rows[element] = uint4(x, x + 1u, x + 2u, x + 3u);
    }
#ifdef XL_HOST
    AllMemoryBarrierWithGroupSync();
#endif
    if (!(row & 1u) && col == 7u) {
        uint4 value = packed_rows[element];
        observed[row] = value.x + value.y * 3u + value.z * 5u + value.w * 7u;
    }
}
