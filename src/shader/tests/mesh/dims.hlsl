// own mesh test: texture sizes computed by the compiler from descriptor words (GetDimensions of 1D textures, and an
// index clamped to them), the title's form in 1,822 mesh programs; the translation reads a synthetic descriptor of
// the host's view (README.md, 2c). Views: 100 texels with 7 levels, the same resource seen from level 2 (4 levels:
// the console's BASE_LEVEL shift), a null view, a 2D texture
// mesh 1
// gfx --srv 1d,1dv,null1d,2d --targets f,u
#define RS "CBV(b0), DescriptorTable(SRV(t0, numDescriptors=4))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture1D<float4> ta : register(t0);
Texture1D<float4> tb : register(t1);
Texture1D<float4> tn : register(t2);
Texture2D<float4> t2 : register(t3);
struct V { float4 pos : SV_Position; float4 color : COLOR0; nointerpolation uint4 d : D0; };
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(32, 1, 1)]
void ms_main(uint tid : SV_GroupThreadID, out vertices V v[3], out indices uint3 t[1])
{
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        float2 p = float2(tid == 1 ? 0.9 : -0.9, tid == 2 ? 0.9 : -0.8);
        uint wa, la, wb, lb, wn, ln, w2, h2, l2;
        ta.GetDimensions(0, wa, la);
        tb.GetDimensions(0, wb, lb);
        tn.GetDimensions(0, wn, ln);
#ifdef XL_HOST
        // a null view: the console's descriptor words are 0, from which this compiler's code computes width 1 and
        // 1 level (it has no null test; the title's compiler tests word 1 against 0 first); the host reports 0, 0
        if (wn == 0) wn = 1, ln = 1;
#endif
        t2.GetDimensions(0, w2, h2, l2);
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = ta.Load(int2(min(tid * 47, wa - 1), 0)) + tb.Load(int2(min(tid * 13, wb - 1), 1)) * 0.5;
        v[tid].d = uint4(wa | la << 16, wb | lb << 16, wn | ln << 16, w2 | h2 << 12 | l2 << 24);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
struct PSOut { float4 c : SV_Target0; uint4 d : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(V i) { PSOut o; o.c = i.color; o.d = i.d; return o; }
