// Translator 66 (hdrprod): a float value merged from two paths (a float result, the constant 0) stored into an
// R8G8B8A8_UNORM texture (format 28) through a typed Texture2D UAV, against the host compiler's. The console compiler
// leaves float evidence in the store's block here, so this test proves the float4 store, not the path rule itself: the
// path rule and its control (the old block-local rule, refused by name) are shader_test's merged-store fixture, which
// encodes the HDR producer's shape (e7c9a221c8ed1615, root 1 entry 18) directly.
// dispatch 64 1 1
// gpu --tex2d-format 28
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
StructuredBuffer<uint> B : register(t1);
RWStructuredBuffer<uint> O : register(u0);
RWTexture2D<float4> U : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    float v = 0;
    [branch] if (B[i] & 3) {
        float s = 0;
        for (uint k = 0; k < (A[i] & 7); k++) s += asfloat((A[(i + k + 1) & 4095] & 0x007fffffu) | 0x3f000000u);  // [0.5, 1)
        v = s * 0.125;
    }
    O[i] = i;
    U[uint2(i & 63, i >> 6)] = v.xxxx;
}
