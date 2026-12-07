// Shared body of chanclass_f / chanclass_d / chanclass_u (translator 60, channel classes; README.md 0 "Channel class").
// The title's lighting programs read texels whose values they only test against 0, move across branches, store as they
// are, or copy into a scalar register (v_readfirstlane): no instruction says whether the view holds floats or integers,
// and the same program is bound to float views (UNORM, depth) and to integer views (UINT, stencil). The translation
// declares such a read both ways and the channel-class constant picks the declaration that matches the bound view;
// the reference reads the texture with the declaration that matches it. Every output word is the texel's bits.
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint> A : register(t0);
#ifdef CHAN_FLOAT
Texture2D<float4> T : register(t1);
#define BITS(v) asuint(v)
#else
Texture2D<uint4> T : register(t1);
#define BITS(v) (v)
#endif
RWStructuredBuffer<uint> O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID)
{
    uint i = id.x;
    uint2 c = uint2(i & 63u, (i >> 6) & 63u);
    uint4 a = BITS(T.Load(int3(c, 0)));
    uint r;
    // a zero test (v_cmp_ne_u32 0), the texel moved across the branch
    [branch] if (a.x != 0u) r = a.y;
    else r = A[i];
    // a second texel used only after a branch, through logic
    uint4 b = BITS(T.Load(int3(c ^ 7u, 0)));
    [branch] if (A[i] & 1u) r ^= b.z;
    else r = (r & 0xffff0000u) | (b.w & 0xffffu);
    // a group-uniform texel through a scalar register (the same in every lane: wave size independent)
    uint u = WaveReadLaneFirst(BITS(T.Load(int3(g.x & 63u, 5, 0))).x);
    O[i] = r;
    P[i] = u ^ a.w;
}
