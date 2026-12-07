// refuse-ps whole-wave section
// own graphics test: wave reductions in the pixel stage (whole-wave sections, README 10.2 / 10.7). The console compiler
// writes each as `s_or_saveexec -1`, a select of the identity for lanes outside the old EXEC, a lane network (DPP
// quad_perm / dpp8 / row_mirror / row_half_mirror, v_permlanex16, v_readlane of lanes 0 and 32), and the restoring
// move. The translation runs every console wave as one pixel quad at lanes 0..3 and vacant lanes, so each reduction is
// a reduction over the quad's active pixels: this test is packing-SENSITIVE on purpose, and the reference (XL_HOST)
// spells every wave operation as that quad reduction, with the lanes the console code counts (the pixels in EXEC:
// no helper lanes, no discarded pixels, only those inside the branch).
// gfx --srv 2d --samplers lin --targets u,u,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=1)), DescriptorTable(Sampler(s0, numDescriptors=1))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
Texture2D<float4> T : register(t0);
SamplerState S : register(s0);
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
#ifdef XL_HOST
// the quad's lanes in EXEC: reductions over them (identity for the others), the first of them
uint q_or(uint x, bool a) { x = a ? x : 0u; return x | QuadReadAcrossX(x) | QuadReadAcrossY(x) | QuadReadAcrossDiagonal(x); }
uint q_and(uint x, bool a) { x = a ? x : ~0u; return x & QuadReadAcrossX(x) & QuadReadAcrossY(x) & QuadReadAcrossDiagonal(x); }
uint q_min(uint x, bool a) { x = a ? x : ~0u; return min(min(x, QuadReadAcrossX(x)), min(QuadReadAcrossY(x), QuadReadAcrossDiagonal(x))); }
uint q_max(uint x, bool a) { x = a ? x : 0u; return max(max(x, QuadReadAcrossX(x)), max(QuadReadAcrossY(x), QuadReadAcrossDiagonal(x))); }
uint q_sum(uint x, bool a) { x = a ? x : 0u; return x + QuadReadAcrossX(x) + QuadReadAcrossY(x) + QuadReadAcrossDiagonal(x); }
float q_fmax(float x, bool a) { x = a ? x : -1.#INF; return max(max(x, QuadReadAcrossX(x)), max(QuadReadAcrossY(x), QuadReadAcrossDiagonal(x))); }
uint q_first(uint x, bool a)
{
    uint m = a ? 1u : 0u;
    uint k = QuadReadLaneAt(m, 0) != 0u ? 0u : QuadReadLaneAt(m, 1) != 0u ? 1u : QuadReadLaneAt(m, 2) != 0u ? 2u : 3u;
    uint r0 = QuadReadLaneAt(x, 0), r1 = QuadReadLaneAt(x, 1), r2 = QuadReadLaneAt(x, 2), r3 = QuadReadLaneAt(x, 3);
    return k == 0u ? r0 : k == 1u ? r1 : k == 2u ? r2 : r3;
}
#define W_OR(x) q_or(x, act)
#define W_AND(x) q_and(x, act)
#define W_MIN(x) q_min(x, act)
#define W_MAX(x) q_max(x, act)
#define W_SUM(x) q_sum(x, act)
#define W_FMAX(x) q_fmax(x, act)
#define W_FIRST(x) q_first(x, act)
#else
#define W_OR(x) WaveActiveBitOr(x)
#define W_AND(x) WaveActiveBitAnd(x)
#define W_MIN(x) WaveActiveMin(x)
#define W_MAX(x) WaveActiveMax(x)
#define W_SUM(x) WaveActiveSum(x)
#define W_FMAX(x) WaveActiveMax(x)
#define W_FIRST(x) WaveReadLaneFirst(x)
#endif
struct PSOut { uint4 a : SV_Target0; uint4 b : SV_Target1; float4 c : SV_Target2; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    uint2 p = uint2(i.pos.xy);
    uint m = 1u << ((p.x * 7u + p.y * 3u) & 31u);
    uint lo = (p.x ^ (p.y * 5u)) & 63u;
    float fv = i.color.x * 3.0 + i.uv.y;
    // (the console compiler moves the discard below to the start: the discarded pixels are out of EXEC for every
    // reduction, so the reference leaves them out of all)
    bool kill = ((p.x * 3u + p.y) % 7u) == 2u;
#ifdef XL_HOST
    bool act = !IsHelperLane() && !kill;
#endif
    PSOut o;
    o.a = uint4(W_OR(m), W_MIN(lo), W_MAX(lo), W_SUM(lo));
    o.b = uint4(W_SUM(m & 0xffu), W_FIRST(lo + 100u), W_AND(m | lo), 0u);
    o.c = float4(W_FMAX(fv), T.Sample(S, i.uv).xy, 0.0);
    // under a branch that differs between the pixels of a quad
    if (((p.x + p.y * 3u) % 5u) < 3u) {
#ifdef XL_HOST
        act = act && ((p.x + p.y * 3u) % 5u) < 3u;
#endif
        o.b.w = W_MAX(lo * 3u) + W_OR(m) * 7u;
    }
    // after a discard
#ifdef XL_HOST
    act = !IsHelperLane() && !kill;
    uint r = W_MIN(lo + 1000u) + W_MAX(lo);
    if (kill) discard;
#else
    if (kill) discard;
    uint r = W_MIN(lo + 1000u) + W_MAX(lo);
#endif
    o.c.w = (float)r;
    return o;
}
