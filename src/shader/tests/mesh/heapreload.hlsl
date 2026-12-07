// own mesh test: a heap sampler loaded into the first four registers of a dead heap image descriptor (the title's mesh
// programs load an image into s[12:19], later a sampler into s[12:15]; the words in s[16:19] are left-overs,
// not a copy). The sampler's index depends on a value loaded through the image (WaveReadLaneFirst), so its load
// follows the image's last use; then a 2D array is sampled with it. Indices are root constants (--consts 0,1).
// The SDK's compiler puts the 2D image in s[4:11], the array there again and the sampler in s[24:27]; the cook's
// patch= moves the array to the free s[32:39] and the sampler to s[4:7] (its load and the sample's two register
// fields), which leaves the image's words 4..7 in s[8:11]: the title's shape, same views and values.
// target 6_6
// mesh 1
// cook patch=gs:0xf8:F40C010B:F40C080B,gs:0x100:F408060A:F408010A,gs:0x114:00C11200:00281200
// gfx --srv 2d,2darray --samplers lin,point --targets f,u --consts 0,1
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), CBV(b0), RootConstants(num32BitConstants=2, b1), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2))"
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
        SamplerState S = SamplerDescriptorHeap[j];
        Texture2DArray<float4> A = ResourceDescriptorHeap[k1];
        float4 b = A.SampleLevel(S, float3(tid * 0.3 + 0.1, 0.35, 1), 0);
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
