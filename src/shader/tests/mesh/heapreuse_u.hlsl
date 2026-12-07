// own mesh test (as heapreuse.hlsl, with the descriptor-kind records stripped of their code offsets as in the title's
// recorded pipelines: the kinds come from the code, heap_view_hint in lower.cpp): two views of different kinds taken from the descriptor heap one after the other into the SAME
// registers (the title's pixel programs load a 2D texture into s[72:79] and later a 2D array there): the array's
// index depends on a value loaded through the 2D view (WaveReadLaneFirst), so its load must follow the 2D view's last
// use and the compiler reuses the dead registers. The indices are root constants (--consts 0,1): k0 & u is 0.
// target 6_6
// mesh 1
// cook unname=1
// gfx --srv 2d,2darray --targets f,u --consts 0,1
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), CBV(b0), RootConstants(num32BitConstants=2, b1), DescriptorTable(SRV(t0, numDescriptors=2))"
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
        float4 a = T.Load(int3(tid * 7, tid * 5 + 3, 1));
        uint j = k1 | (WaveReadLaneFirst(asuint(a.x)) & k0);
        Texture2DArray<float4> A = ResourceDescriptorHeap[j];
        float4 b = A.Load(int4(tid * 3, 9, 2, 1));
        float2 p = float2(tid == 1 ? 0.9 : -0.9, tid == 2 ? 0.9 : -0.8);
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = a + b * 0.25;
        v[tid].d = uint4(asuint(a.y), asuint(b.z), j, tid);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
struct PSOut { float4 c : SV_Target0; uint4 d : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(V i)
{
    PSOut o;
    o.c = i.color;
    o.d = i.d;
    return o;
}
