// xshader_gputest --r9e5-proof (translator 66 / hdrprod, xs_cast.h): an R32_UINT texture made castable to
// R9G9B9E5_SHAREDEXP. Mode 0 writes the 32-bit patterns base + index through the R32_UINT UAV (as the title's integer
// stores do); mode 1 reads every texel through the R9G9B9E5 view and through the R32_UINT view and compares the
// decoded value with the format's definition, bit for bit (mantissa * 2^(exponent - 24), alpha 1). Mismatches are
// counted; the first texels of every pass are also written out for the CPU's own decode. 256 passes of 4096 x 4096
// texels: all 2^32 patterns.
#define RS "RootConstants(num32BitConstants=2, b0), DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b0) { uint base, mode; };
Texture2D<float4> Shared : register(t0);
Texture2D<uint> Bits : register(t1);
RWTexture2D<uint> Write : register(u0);
RWByteAddressBuffer Out : register(u1);  // [0] mismatches, [4] first mismatching pattern, [16..] samples (16 bytes each)

[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint index = id.y * 4096u + id.x;
    if (mode == 0) {
        Write[id.xy] = base + index;
        return;
    }
    uint p = Bits.Load(int3(id.xy, 0));
    float4 v = Shared.Load(int3(id.xy, 0));
    float scale = asfloat(((p >> 27) + 127u - 24u) << 23);
    float3 ref = float3(p & 511u, (p >> 9) & 511u, (p >> 18) & 511u) * scale;
    bool ok = p == base + index && all(asuint(v.rgb) == asuint(ref)) && asuint(v.a) == 0x3f800000u;
    if (!ok) {
        uint was;
        Out.InterlockedAdd(0, 1u, was);
        if (was == 0) Out.Store(4, p);
    }
    if (index < 256u) Out.Store4(16u + ((base >> 24) * 256u + index) * 16u, asuint(v));
}
