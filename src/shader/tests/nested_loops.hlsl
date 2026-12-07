// A one-trip inner loop leaves its last branch target pointing before the loop.
// A second input takes a backedge. Both must execute the outer latch on fallthrough.
#define RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(SRV(t0), UAV(u0))"
cbuffer Constants : register(b0) { uint bias, scale, limit, width; };
StructuredBuffer<uint> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);

[RootSignature(RS)]
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint acc = A[id.x];
    uint innerCount = 1 + (id.x & 1);
    [loop] for (uint row = 0; row < 2 + (bias & 1); ++row) {
        [loop] for (uint col = 0; col < innerCount; ++col)
            acc = (acc * 33) ^ A[(id.x + row + col) & 4095];
        acc += row + 17;
    }
    O[id.x] = acc;
}
