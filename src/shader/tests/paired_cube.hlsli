#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)),StaticSampler(s0,filter=FILTER_MIN_MAG_MIP_POINT,addressU=TEXTURE_ADDRESS_CLAMP,addressV=TEXTURE_ADDRESS_CLAMP,addressW=TEXTURE_ADDRESS_CLAMP)"
StructuredBuffer<uint> input : register(t0);
TextureCube<float> cube : register(t1);
RWByteAddressBuffer output : register(u0);
SamplerState pointSampler : register(s0);

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
#ifdef XL_HOST
    uint neighbour = input[id.x ^ 1u];
#else
    uint neighbour = WaveReadLaneAt(input[id.x], (id.x & 31u) ^ 1u);
#endif
    uint face = (neighbour + id.x) % 6u;
    float major = (face & 1u) ? -1.0 : 1.0;
    float3 direction = face < 2u ? float3(major, 0.25, -0.5) :
                       face < 4u ? float3(-0.5, major, 0.25) : float3(0.25, -0.5, major);
    output.Store(id.x * 4u, asuint(cube.SampleLevel(pointSampler, direction, (id.x >> 2) & 3u)));
}
