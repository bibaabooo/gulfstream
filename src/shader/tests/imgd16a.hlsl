// 16-bit (d16) image stores and loads on a 2D array (translator 54; the title's offline compute programs store
// `image_store dmask:0xf dim:2D_ARRAY d16`): halves packed two to a register, low half first. Each thread
// loads one texel (d16 load of the bench's initial random bits), stores a texel made from its input bits and the
// loaded halves into the same place (one thread per texel, every 8th texel left as it was) and writes the loaded
// halves to the output buffer; both the texture and the buffer are compared.
// dispatch 32 1 1
// target cs_6_2
// console -enable-16bit-types
// gpu --tex2da16
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> input : register(t0);
RWStructuredBuffer<uint> output : register(u0);
RWTexture2DArray<float16_t4> img : register(u1);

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
    uint x = gi & 31, z = (gi >> 5) + 2 * (g.x >> 3), y = g.x & 7;  // every texel of the 32 x 8 x 8 array once
    uint a = input[id.x], b = input[id.x + 2048];
    float16_t4 r = img[uint3(x, y, z)];
    uint lo = canon_nan2((uint)asuint16(r.x) | ((uint)asuint16(r.y) << 16)), hi = canon_nan2((uint)asuint16(r.z) | ((uint)asuint16(r.w) << 16));
    a ^= lo & 0x80008000u, b += hi & 0x3ff03ffu;
    a = no_nan2(a), b = no_nan2(b);
    float16_t4 v = float16_t4(asfloat16((uint16_t)a), asfloat16((uint16_t)(a >> 16)), asfloat16((uint16_t)b), asfloat16((uint16_t)(b >> 16)));
    if ((gi & 7) != 5) img[uint3(x, y, z)] = v;
    output[id.x] = lo ^ (hi * 3u);
}
