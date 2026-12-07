// Wave32 sampler S# occupies s104:s107. A 64-bit move writes its last two words to VCC.
// dispatch 64 1 1
// console -D__XBOX_ENABLE_WAVE32=1
// patch-native 44:BE8103FF:BEE903FF,4c:BE8203FF:BEEA04FF,54:BE830B81:BEEB0B81,98:B0003012:B0683012,a0:00020102:03420102
// patch-offline 84:B00C3012:B0683012,88:920D8C8C:92698C8C,8c:BE8E04FF:BEEA04FF,cc:00640202:03440202
// gpu --sample-t1
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, " \
           "addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP)"
StructuredBuffer<uint> input : register(t0);
Texture2D<float> tex : register(t1);
SamplerState linearClamp : register(s0);
RWStructuredBuffer<uint> output : register(u0);

[RootSignature(RS)]
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = input[id.x];
    float2 uv = float2(bits & 127, (bits >> 4) & 127) * (1.0 / 64.0) - 0.2;
    output[id.x] = asuint(tex.SampleLevel(linearClamp, uv, 0));
}
