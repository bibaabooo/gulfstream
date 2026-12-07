// own graphics test: the undefined lane-mask merge (README.md 10.1), the title's form. A uniform mode switch (root
// constant 0) decides per pixel whether to keep it; the cooker lowers the boolean phi to D = (P & ~EXEC) | (new & EXEC),
// where P is written only on the arm that narrows EXEC and is undefined on the others, and uses D only as L & D (L the
// live mask saved at entry, inside EXEC on every arm), then EXEC = wqm(L & D) (the title: ps de39fb7edecd28ca +0x9e4).
// The SDK's compilers make the phi a vector register, so the cook's patch= writes the title's sequence over the region
// +0x80..+0xfc of the cooked pixel program (vcc = bit test t of the pixel position at +0x7c, L = s[2:3] at +0x1c):
//   +0x80  s_cmp_lg_u32 s10, 2; s_cbranch_scc0 MERGE        mode 2: keep = t (P undefined, EXEC = wqm(L))
//   +0x88  s_cmp_lg_u32 s10, 1; s_cbranch_scc1 MODE0
//   +0x90  s_mov_b64 s[42:43], 0; s_and_saveexec_b64 s[8:9], vcc; s_cbranch_execz MERGE (a skip edge)
//   +0x9c  v_cmp_lt_f32 vcc, 0.5, v2; s_branch MERGE           mode 1: keep = t && color.x > 0.5 (P = 0 outside EXEC)
//   +0xa4  MODE0: s_mov_b64 vcc, -1                              other modes: keep (P undefined)
//   +0xa8  MERGE: s_andn2_b64 s[40:41], s[42:43], exec; s_and_b64 s[42:43], vcc, exec; s_or_b64 s[40:41], s[40:41], s[42:43]
//   +0xb4  s_not_b64 s[44:45], s[40:41]; s_andn2_b64 s[2:3], s[2:3], s[44:45]; s_wqm_b64 exec, s[2:3]; s_cbranch_execz (all discarded)
// then the cooked code samples and exports with EXEC = L & D. undefmerge_m1 / _m0 run modes 1 and 0. The reference
// (XL_HOST) is the per-pixel meaning; the pair is not run (the container has the unpatched code).
// offline only
// cook patch=ps:0x80:BF850003:BF07820A,ps:0x84:D5010007:BF840008,ps:0x88:01A90280:BF07810A,ps:0x8c:BF820016:BF850005,ps:0x90:BF07830A:BEAA0480,ps:0x94:BF850031:BE88246A,ps:0x98:D5010007:BF880003,ps:0x9c:01A90280:7C0204F0,ps:0xa0:8980C16A:BF820001,ps:0xa4:BE882400:BEEA04C1,ps:0xa8:BF88000D:8AA87E2A,ps:0xac:BF800000:87AA7E6A,ps:0xb0:360C0CBF:88A82A28,ps:0xb4:360E0ABF:BEAC0828,ps:0xb8:BF8CC07F:8A822C02,ps:0xbc:F0001308:BEFE0A02,ps:0xc0:00040606:BF880031,ps:0xc4:BF8C3F70:BF800000,ps:0xc8:7C0A0C80:BF800000,ps:0xcc:D4060000:BF800000,ps:0xd0:00020507:BF800000,ps:0xd4:8780006A:BF800000,ps:0xd8:D5010007:BF800000,ps:0xdc:00010280:BF800000,ps:0xe0:BEFE0408:BF800000,ps:0xe8:BE80047E:BF800000,ps:0xec:7DA40E80:BF800000,ps:0xf0:8A827E02:BF800000,ps:0xf4:BF840024:BF800000,ps:0xf8:BE880A02:BF800000,ps:0xfc:87FE0800:BF800000
// gfx --srv 2d --samplers lin --targets f --consts 2,165
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), RootConstants(num32BitConstants=2, b1), DescriptorTable(SRV(t0, numDescriptors=1)), DescriptorTable(Sampler(s0, numDescriptors=1))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint mode, bits; };
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
struct VIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VOut vs_main(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1);
    o.color = i.color;
    o.uv = i.uv;
    return o;
}
[RootSignature(RS)]
float4 ps_main(VOut i) : SV_Target0
{
    uint2 p = uint2(i.pos.xy);
    bool t = ((bits >> ((p.x ^ p.y) & 7)) & 1) != 0;
    bool keep;
#ifdef XL_HOST
#ifdef XL_UNDEFSKIP
    // (tests/gfx/undefskip.hlsl: the other patch over the same cooked program)
    keep = mode == 2 ? t : mode == 1 ? (!t && i.color.x > 0.5) : true;
#else
    keep = mode == 2 ? t : mode == 1 ? (t && i.color.x > 0.5) : true;
#endif
#else
    [branch] if (mode == 2) keep = t;
    else if (mode == 3) { keep = t; [branch] if (!t) { float4 a = tex.Load(int3(p & 63, 0)); keep = a.x != 0 && a.y >= i.color.x; } }
    else if (mode == 1) { keep = false; [branch] if (t) { float4 a = tex.Load(int3(p & 63, 0)); keep = a.x != 0 && a.y >= i.color.x; } }
    else keep = true;
#endif
#ifdef XL_HOST
    // (sampled before the discard: the console samples in whole quad mode, a discarded pixel's coordinates still count
    // for its quad's derivatives)
    float4 c = tex.Sample(smp, i.uv);
    if (!keep) discard;
    return c * i.color;
#else
    if (!keep) discard;
    return tex.Sample(smp, i.uv) * i.color;
#endif
}
