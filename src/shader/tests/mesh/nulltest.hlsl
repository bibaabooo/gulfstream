// own mesh test: the title's null test of a descriptor (1,815 of its mesh programs): word 1 of an image descriptor is
// compared with 0 (it is 0 exactly in the null descriptor) and a texture size computed from the words is replaced by 0
// for a null view (README.md, 2c). No SDK compiler makes such a test for our programs, so the SDK's compiler makes
// two uniform tests of constants here (k1 != 0, k2 != 0, each selecting a size or 0) while both descriptors are
// loaded, and the cook (test option patch=, README.md 2b) turns them into the title's forms on word 1 of ta (s5) and
// tn (s21): s_cmp_eq_i32 s5, 0 with the select's operands exchanged (the title's exact form), s_cmp_lg_u32 s21, 0.
// The cook fails if the compiler's code ever differs from the words below.
// mesh 1
// gfx --srv 1d,1dv,null1d,2d --targets f,u
// cook patch=gs:0xf4:bf078002:bf008005,gs:0xfc:851e8010:851e1080,gs:0x100:bf078003:bf078015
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
        uint wa, la, wn, ln;
        ta.GetDimensions(0, wa, la);
        tn.GetDimensions(0, wn, ln);
#ifdef XL_HOST
        // the patched console code: a size survives exactly when the view is not null (the host's GetDimensions
        // gives width 0 for a null view, the console's descriptor word 1 is 0); and the SDK compiler's own width of
        // a null view is 1 with 1 level (tests/mesh/dims)
        bool keep_a = wa != 0, keep_n = wn != 0;
        if (wn == 0) wn = 1, ln = 1;
#else
        bool keep_a = asuint(tint.x) != 0, keep_n = asuint(tint.y) != 0;
#endif
        uint za = keep_a ? wa : 0;
        uint zn = keep_n ? wn : 0;
        v[tid].pos = float4(p * offset_scale.zw + offset_scale.xy, 0.5, 1);
        v[tid].color = ta.Load(int2(min(tid * 47, za - 1), 0)) + tn.Load(int2(tid, 0));
        v[tid].d = uint4(za | la << 16, zn | ln << 16, wa, wn);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
struct PSOut { float4 c : SV_Target0; uint4 d : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(V i) { PSOut o; o.c = i.color; o.d = i.d; return o; }
