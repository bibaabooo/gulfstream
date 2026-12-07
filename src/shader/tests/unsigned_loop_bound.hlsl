// Evaluate the inclusive loop's exit predicate at the last uint and after wrap.
// Only a single step is needed for either probe.
#define RS "DescriptorTable(SRV(t0),UAV(u0))"
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = A[id.x];
    uint divisor = (bits & 1u) * 8u;
    uint numerator = 24u + 8u * ((bits >> 1) & 3u);
    uint coord = 1u + (id.x & 3u);
#ifdef XL_HOST
    uint bound = divisor ? (numerator / 8u) * (coord + 1u) : 0xffffffffu;
#else
    float extent = (float)numerator * rcp((float)divisor);
    uint bound = (uint)(extent * (float)coord + extent);
#endif
    uint counter = 0xfffffffeu + (id.x & 1u);
    uint nextCounter = counter + 1u;
    O[id.x] = bound ^ (nextCounter > bound ? 0x40000000u : 0u);
}
