// own graphics test: uniform lane masks. Uniform conditions (root constants tested by bits, compared with each other)
// combined with per-pixel conditions by and, or, xor and not: the compiler makes s_cselect -1, 0 into scalar registers
// (not VCC) and then mask logic with compare results, v_cndmask by them, and reads of such registers as numbers.
// The 32-lane variant is w32_umask.
// offline: the cook turns the four s_cselect exec, 0 of the SDK compiler into the title's s_cselect -1, 0 (the same
// bits in every active lane), so that the offline translation takes them as uniform masks; and the first two bit tests
// of the root constants go through vcc_lo and vcc_hi (written and read as numbers before the first compare writes VCC:
// the title's compiler parks numbers in VCC so)
// cook patch=ps:0x34:858E807E:858E80C1,ps:0x5c:8584807E:858480C1,ps:0x64:8586807E:858680C1,ps:0x7c:8588807E:858880C1,ps:0x20:8700830A:876A830A,ps:0x2c:BF078000:BF07806A,ps:0x40:87008C0B:876B8C0B,ps:0x48:BF078000:BF07806B
// gfx --targets f,f --consts 5,8
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0), RootConstants(num32BitConstants=2, b1)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { uint k0, k1; };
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
struct PSOut { float4 a : SV_Target0; float4 b : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VOut i)
{
    // adds only: the console compiler contracts a * b + c into a fused multiply-add, the host's does not
    float s = i.uv.x - 0.25, c = i.uv.y + i.color.x;
    bool u0 = (k0 & 3) != 0, u1 = (k1 & 12) != 0, u2 = k0 > k1, u3 = (k0 ^ k1) == 13;
    bool v0 = i.color.x > 0.5, v1 = i.color.y < 0.25, v2 = i.uv.x > i.uv.y, v3 = s > c;
    PSOut o;
    float x = (u0 && v0) ? s : c;
    float y = (u1 || v1) ? s - i.color.z : c + i.color.w;
    float z = (u2 != v2) ? x + y : x - y;
    float w = !(u3 && v3) ? s + x : c - y;
    float p = (u0 && v1) || (u1 && v2) ? z : w;
    float q = !(u2 || v0) ? p + 1.0 : p - 0.5;
    o.a = float4(x, y, z, w);
    o.b = float4(p, q, (u0 && u1) || v3 ? 1.0 : 0.25, (u2 && v1) != (u3 && v2) ? s : c);
#if defined(XL_HOST) && defined(UMASK_NOT64)
    o.b.z = !u0 || v3 ? 1.0 : 0.25;  // umask64.hlsl: the patched s_not_b64
#endif
    return o;
}
