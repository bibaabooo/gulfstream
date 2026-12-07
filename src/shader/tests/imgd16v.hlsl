// 16-bit (d16) image stores and loads on a 3D image of one channel (translator 54; the title's offline compute programs store
// `image_store dmask:0x1 dim:3D d16`): halves packed two to a register, low half first. Each thread
// loads one texel (d16 load of the bench's initial random bits), stores a texel made from its input bits and the
// loaded halves into the same place (one thread per texel, every 8th texel left as it was) and writes the loaded
// halves to the output buffer; both the texture and the buffer are compared.
// dispatch 32 1 1
// target cs_6_2
// console -enable-16bit-types
// gpu --tex3d16r
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> input : register(t0);
RWStructuredBuffer<uint> output : register(u0);
RWTexture3D<float16_t> img : register(u1);

// NaN payloads: a d16 load passes the view's float conversion (host: half -> f32 -> half), which keeps a NaN a NaN
// but not its payload bits (the host's own conversion; measured: every NaN half differs, nothing else). So the
// loaded halves have each NaN canonicalised to 0x7e00 before they are used (NaN-ness is compared, the payload not), and
// the halves stored carry no NaN (exponent 31 with a mantissa becomes infinity of that sign).
uint canon_nan(uint h) { return (h & 0x7c00u) == 0x7c00u && (h & 0x3ffu) != 0u ? 0x7e00u : h; }
uint canon_nan2(uint w) { return canon_nan(w & 0xffffu) | (canon_nan(w >> 16) << 16); }
uint no_nan(uint h) { return (h & 0x7c00u) == 0x7c00u ? h & 0xfc00u : h; }
uint no_nan2(uint w) { return no_nan(w & 0xffffu) | (no_nan(w >> 16) << 16); }

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 g : SV_GroupID)
{
    // 128 x 8 x 8 texels: each of the 2048 threads takes four along x
    uint x = (gi & 31) * 4, y = g.x & 7, z = (gi >> 5) + 2 * (g.x >> 3);
    uint a = input[id.x], loaded = 0;
    for (uint k = 0; k < 4; k++) {
        float16_t r = img[uint3(x + k, y, z)];
        uint h = canon_nan((uint)asuint16(r));
        loaded = (loaded << 8) ^ h;
        if (((gi + k) & 7) != 5) img[uint3(x + k, y, z)] = asfloat16((uint16_t)no_nan((((a >> (k * 8)) * 0x0101u) ^ h) & 0xffffu));
    }
    output[id.x] = loaded;
}
