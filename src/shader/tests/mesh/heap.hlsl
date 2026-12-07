// own mesh test: textures taken from the descriptor heap by index (ResourceDescriptorHeap, the title's mesh programs
// load 2D and 1D textures so): Load of a 2D texture, a 1D texture and a 2D array, a float texture, the size of a 1D
// texture computed from its descriptor words (README.md, 2c) in the mesh stage; a 2D load in the pixel stage. The
// indices are root constants (--consts), so the compiler cannot fold them; the bench's heap holds the table's views.
// target 6_6
// mesh 1
// gfx --srv 2d,1d,2darray,r32 --targets f,u --consts 0,1
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), CBV(b0), RootConstants(num32BitConstants=2, b1), DescriptorTable(SRV(t0, numDescriptors=4))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint k0, k1; };
struct V { float4 pos : SV_Position; float4 color : COLOR0; nointerpolation uint4 d : D0; };
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, out vertices V v[3], out indices uint3 t[1])
{
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        Texture2D<float4> T = ResourceDescriptorHeap[k0];
        Texture1D<float4> L = ResourceDescriptorHeap[k1];
        Texture2DArray<float4> A = ResourceDescriptorHeap[k1 + 1u];
        Texture2D<float> R = ResourceDescriptorHeap[k1 + 2u];
        uint wl, ll;
        L.GetDimensions(0, wl, ll);
        float2 p = float2(tid == 1 ? 0.9 : -0.9, tid == 2 ? 0.9 : -0.8);
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = T.Load(int3(tid * 7, tid * 5 + 3, 1)) + L.Load(int2(min(tid * 41, wl - 1), 0)) * 0.5 + A.Load(int4(tid * 3, 9, 2, 1)) * 0.25;
        v[tid].d = uint4(asuint(R.Load(int3(tid * 9 + 2, 4, 0))), wl | ll << 16, asuint(T.Load(int3(5, tid, 0)).y), tid);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
struct PSOut { float4 c : SV_Target0; uint4 d : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(V i)
{
    Texture2D<float4> T = ResourceDescriptorHeap[k0];
    PSOut o;
    o.c = i.color + T.Load(int3(uint2(i.pos.xy) & 63u, 0));
    o.d = i.d;
    return o;
}
