// The checked patches replace the sampler operand with four words loaded from root CBV b0.
// dispatch 64 1 1
// console -D__XBOX_ENABLE_WAVE32=1
// patch-native 6c:F4280008:F4280608,78:89000100:89001918,84:89000200:89001A00,8c:89000300:89001B00,dc:00020102:00C20102
// patch-offline 9c:F4280306:F4280606,a4:B0183012:BF800000,a8:92198C8C:BF800000,ac:BE9A04FF:BF800000,b0:14000000:BF800000,c0:890C0D0C:890C1918,c4:890C0E0C:890C1A0C,d0:04041E0C:0404360C
// gpu --sample-t1 --runtime-samplers
#define CLAMP "addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP"
#ifdef XL_COMPARE
#define SAMPLERS "StaticSampler(s0, filter=FILTER_COMPARISON_MIN_MAG_MIP_POINT, comparisonFunc=COMPARISON_LESS, " CLAMP "), " \
                 "StaticSampler(s1, filter=FILTER_COMPARISON_MIN_MAG_MIP_POINT, comparisonFunc=COMPARISON_GREATER, " CLAMP ")"
#else
#define SAMPLERS "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, " CLAMP "), " \
                 "StaticSampler(s1, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, " CLAMP ")"
#endif
#define RS "CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)), " \
           SAMPLERS
cbuffer Constants : register(b0) { uint4 keys[2]; }
StructuredBuffer<uint> input : register(t0);
Texture2D<float> tex : register(t1);
#ifdef XL_COMPARE
SamplerComparisonState first : register(s0);
SamplerComparisonState second : register(s1);
#define SAMPLE(s) tex.SampleCmpLevelZero(s, uv, 0.5)
#else
SamplerState first : register(s0);
SamplerState second : register(s1);
#define SAMPLE(s) tex.SampleLevel(s, uv, 0)
#endif
RWStructuredBuffer<uint> output : register(u0);

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    uint select = group.x & 1;
    uint4 words = keys[select];
    uint bits = input[id.x] + (words.x ^ words.y ^ words.z ^ words.w);
    float2 uv = float2(bits & 127, (bits >> 4) & 127) * (1.0 / 64.0) - 0.2;
#ifdef XL_HOST
    float value = select == 0 ? SAMPLE(first) : SAMPLE(second);
#else
    float value = SAMPLE(first);
#endif
    output[id.x] = asuint(value);
}
