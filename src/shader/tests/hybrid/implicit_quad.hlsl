// The compiler remaps its linear lanes into 2x2 quads for this 8x8 source group.
// The two axis slopes and the two halves of the group yield different mip levels.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, maxAnisotropy=1)"
Texture2D<float> tex : register(t1);
SamplerState samp : register(s0);
RWStructuredBuffer<uint> output : register(u0);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_GroupThreadID, uint3 group : SV_GroupID) {
    float2 uv = (float2(id.xy) + 0.5) * float2(0.03125, id.y < 4 ? 0.0625 : 0.25);
    uint offset = group.x * 128 + id.y * 16 + id.x * 2;
    output[offset] = asuint(tex.CalculateLevelOfDetailUnclamped(samp, uv));
    output[offset + 1] = asuint(tex.Sample(samp, uv));
}
