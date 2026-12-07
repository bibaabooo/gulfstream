// own graphics test: cube maps (the console code projects the direction itself: v_cubeid/sc/tc/ma_f32, v_rcp_f32,
// coordinates 1.5 + sc / |2 major|, then image_sample_* dim:CUBE on (u, v, face)).
// t0: directions from the pixel position whose projection is exact on the console (|major| a power of two, the other
// components multiples of |major| / 4, ties |x| = |y| = |z| among them): the reference samples the cube with the same
// directions, so face choice, signs and the coordinate mapping must agree bit for bit (trilinear at a level, level 0).
// t1 ("cubea"): directions with arbitrary bits (interpolated, every sign); the reference reads a 2D-array view of the
// same texture at the face and coordinates it computes itself with the instruction set's formulas (point sampling at
// integer levels, and point within a level / linear between levels at fractional ones: no filter crosses a face edge),
// so the host's cube unit must receive exactly the console's face coordinates.
// Gradients (image_sample_d on a cube) are refused by the translator: with the console compiler's face derivatives
// mapped exactly onto the host's cube, the host's cube level of detail differs from its 2D-array one for the same face
// derivatives in 252 of 21,005 pixels (README 10.6); the material for that is in the README, not in this test.
// gfx --srv cube,cubea --samplers lin,point,pml --targets f,f,f,f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=3))"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
TextureCube<float4> T : register(t0);
#ifdef XL_HOST
Texture2DArray<float4> A : register(t1);
#else
TextureCube<float4> A : register(t1);
#endif
SamplerState S : register(s0);
SamplerState P : register(s1);
SamplerState Q : register(s2);
struct VIn { float3 pos : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct VOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; nointerpolation float4 vt : TEXCOORD1; };
#ifdef XL_HOST
// the instruction set's v_cube* and the console compiler's coordinates (v_rcp_f32, then an unfused multiply-add)
float3 console_cube(float3 d)
{
    float x = d.x, y = d.y, z = d.z, id, sc, tc, ma;
    if (abs(z) >= abs(x) && abs(z) >= abs(y)) { id = z < 0 ? 5 : 4; sc = z < 0 ? -x : x; tc = -y; ma = 2 * z; }
    else if (abs(y) >= abs(x)) { id = y < 0 ? 3 : 2; sc = x; tc = y < 0 ? -z : z; ma = 2 * y; }
    else { id = x < 0 ? 1 : 0; sc = x < 0 ? z : -z; tc = -y; ma = 2 * x; }
    precise float r = rcp(abs(ma));
    precise float ps = sc * r, pt = tc * r;
    precise float u = ps + 1.5, v = pt + 1.5;
    return float3(u, v, id);
}
#endif
[RootSignature(RS)]
VOut vs_main(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1);
    o.color = i.color;
    o.uv = i.uv;
    // the vertex stage (lane model): a direction from the vertex's own values, point sampling at level 1
    float3 r = float3(i.uv.y - 0.5, i.color.z - 0.4, i.color.x - 0.6);  // one operation each: nothing to contract or reassociate
#ifdef XL_HOST
    float3 c = console_cube(r);
    o.vt = A.SampleLevel(P, float3(c.x - 1.0, c.y - 1.0, c.z), 1);
#else
    o.vt = A.SampleLevel(P, r, 1);
#endif
    return o;
}
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; float4 d : SV_Target3; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    uint2 p = uint2(i.pos.xy);
    uint cell = (p.x >> 3) + (p.y >> 3) * 32;
    float a = ((float)(p.x & 7) - 4.0) * 0.25, b = ((float)(p.y & 7) - 4.0) * 0.25;  // -1 .. 0.75: ties at -1
    float m = exp2((float)(cell % 5) - 2.0);
    uint f = (cell / 5) % 6;
    float mj = (f & 1) ? -m : m, o1 = a * m, o2 = ((cell & 8) ? -b : b) * m;
    float3 d = (f >> 1) == 0 ? float3(mj, o1, o2) : (f >> 1) == 1 ? float3(o2, mj, o1) : float3(o1, o2, mj);
    PSOut o;
    o.a = T.SampleLevel(S, d, (float)(cell % 9) * 0.75);
    o.b = T.SampleLevel(P, d, 0) + i.vt * 4.0;
    // arbitrary directions: interpolated values, every sign, point sampling at a level
    float3 r = float3(i.uv, i.color.x) * 2 - 1;
    float lv = (float)(cell % 6);
    float fl = (float)(cell % 5) * 0.6 + i.uv.x;
#ifdef XL_HOST
    float3 c = console_cube(r), cf = float3(c.x - 1.0, c.y - 1.0, c.z);
    o.d = A.SampleLevel(P, cf, lv);
    o.c = A.SampleLevel(Q, cf, fl);
#else
    o.d = A.SampleLevel(P, r, lv);
    o.c = A.SampleLevel(Q, r, fl);
#endif
    return o;
}
