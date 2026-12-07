// Gathers with texel offsets (translator 54): image_gather4_lz_o with constant offsets (the title's form: a v_mov of
// the packed X = [5:0], Y = [13:8] six-bit signed offsets) and with offsets computed per thread (-32..31), on the
// four address modes (wrap, mirror, clamp, border; wrap with a mirrored V: with both wrapped, the ACO cook builds the
// sampler words with s_bitreplicate_b64_b32, which the translator does not take) and at coordinates on, near and beyond the image's edges, every
// channel of the footprint. The reference is the host's own Gather with the same offsets: the texture unit adds the
// offset to the integer texel address and applies the address mode afterwards (ISA 8.2.5; D3D gather4_po), so an
// offset that crosses the edge must take the mode's texel, which a coordinate shifted by offset / size would not.
// dispatch 64 1 1
// gpu --sample-t1
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_WRAP, addressV=TEXTURE_ADDRESS_MIRROR), " \
           "StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_MIRROR, addressV=TEXTURE_ADDRESS_CLAMP), " \
           "StaticSampler(s2, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_MIRROR), " \
           "StaticSampler(s3, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_OPAQUE_WHITE)"
StructuredBuffer<uint> input : register(t0);
Texture2D<float> tex : register(t1);
SamplerState wrap : register(s0);
SamplerState mirror : register(s1);
SamplerState clampm : register(s2);
SamplerState border : register(s3);
RWStructuredBuffer<uint> output : register(u0);

float pick(float4 g, uint c) { return c == 0 ? g.x : c == 1 ? g.y : c == 2 ? g.z : g.w; }

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = input[id.x];
    // texel corners and centres from -6 to 70 texels (the image is 64 x 64), plus a sub-texel part now and then
    float2 uv = (float2(bits % 77, (bits >> 7) % 77) - 6.0) * (1.0 / 64.0);
    if (bits & 0x40000) uv += float2(0.5, 0.25) / 64.0;
    if (bits & 0x80000) uv.y += 1.0 / 4096.0;
    int2 dyn = int2((int)((bits >> 20) & 63) - 32, (int)((bits >> 26) & 63) - 32);
    // every sampler in every thread (a sampler chosen per thread would be data, not the constant words the title's
    // immediate samplers are); each term weighted by its own power of two, so the sum is exact and every term shows
    uint c = id.x & 3;
    float r = pick(tex.GatherRed(wrap, uv, int2(2, 0)), c) + pick(tex.GatherRed(wrap, uv, int2(-1, 1)), c ^ 1) * 2.0;
    r += pick(tex.GatherRed(wrap, uv, dyn), c ^ 2) * 4.0;
    r += pick(tex.GatherRed(mirror, uv, int2(1, -1)), c) * 8.0 + pick(tex.GatherRed(mirror, uv, int2(-8, 7)), c ^ 3) * 16.0;
    r += pick(tex.GatherRed(mirror, uv, dyn), c ^ 1) * 32.0;
    r += pick(tex.GatherRed(clampm, uv, int2(0, 2)), c) * 64.0 + pick(tex.GatherRed(clampm, uv, int2(7, -8)), c ^ 2) * 128.0;
    r += pick(tex.GatherRed(clampm, uv, dyn), c ^ 3) * 256.0;
    r += pick(tex.GatherRed(border, uv, int2(-1, -1)), c) * 512.0 + pick(tex.GatherRed(border, uv, int2(3, 5)), c ^ 1) * 1024.0;
    r += pick(tex.GatherRed(border, uv, dyn), c ^ 2) * 2048.0;
    output[id.x] = asuint(r);
}
