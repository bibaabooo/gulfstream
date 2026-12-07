// v_cubeid_f32, v_cubesc_f32, v_cubetc_f32, v_cubema_f32 as data (translator 54: also in the wave model; four of the
// title's compute programs use them without sampling). The console compiler emits them only for cube sampling, so the
// test computes x * y + (z + k) four times and the checked patches (patch-native, patch-offline) replace that
// region (the adds, the v_fma_f32 and the v_fmac_f32s; native: and the address shift, moved) by the four cube
// instructions of (x, y, z) into the same four result registers. The reference spells the instruction set's definitions: the major axis is z when
// |z| >= |x| and |z| >= |y|, else y when |y| >= |x|, else x (ties and NaN included: a NaN compares false), a sign test
// is "< 0" (-0 counts as positive), ma = 2 * the major component.
// Operands: every combination of 0, -0, +-1, +-2, +-0.5, +-inf, NaN and random floats (ties on every pair of axes; 74
// threads with a -0 major, about 2,300 with a tie).
// dispatch 64 1 1
// gpu --raw u0
// patch-native 3a4:061606F2:D544000A,3a8:061806F4:040E0D09,3ac:061A06F6:D545000B,3b0:D54B000A:040E0D09,3b4:040E0D09:D546000C,3b8:34000084:040E0D09,3bc:56160D09:D547000D,3c0:56180D09:040E0D09,3c4:561A0D09:34000084
// patch-offline 474:060C10F4:D5440004,478:060E10F6:04221B0B,47c:060A10F2:D5450005,480:D54B0004:04221B0B,484:04221B0B:D5460006,488:560C1B0B:04221B0B,48c:560E1B0B:D5470007,490:560A1B0B:04221B0B
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0))"
StructuredBuffer<uint> input : register(t0);
RWByteAddressBuffer output : register(u0);

uint mix(uint u)
{
    u ^= u >> 16; u *= 0x7feb352du; u ^= u >> 15; u *= 0x846ca68bu; return u ^ (u >> 16);
}

uint pick(uint k, uint random)
{
    // (selects, not a table: a constant table in the code would be read through s_getpc_b64)
    uint r = (random & 0x7fffffu) | ((random >> 3) & 0x80000000u) | 0x3f000000u;
    r = k == 0 ? 0x00000000u : k == 1 ? 0x80000000u : k == 2 ? 0x3f800000u : k == 3 ? 0xbf800000u : r;
    r = k == 4 ? 0x40000000u : k == 5 ? 0xc0000000u : k == 6 ? 0x3f000000u : k == 7 ? 0xbf000000u : r;
    return k == 8 ? 0x7f800000u : k == 9 ? 0xff800000u : k == 10 ? 0x7fc00001u : r;
}

#ifdef XL_HOST
uint axis(float x, float y, float z) { return abs(z) >= abs(x) && abs(z) >= abs(y) ? 2u : abs(y) >= abs(x) ? 1u : 0u; }
float isa_id(float x, float y, float z) { uint a = axis(x, y, z); float m = a == 2u ? z : a == 1u ? y : x; return (float)(a * 2u + (m < 0.0 ? 1u : 0u)); }
float isa_sc(float x, float y, float z) { uint a = axis(x, y, z); return a == 2u ? (z < 0.0 ? -x : x) : a == 1u ? x : (x < 0.0 ? z : -z); }
float isa_tc(float x, float y, float z) { uint a = axis(x, y, z); return a == 2u ? -y : a == 1u ? (y < 0.0 ? -z : z) : -y; }
float isa_ma(float x, float y, float z) { uint a = axis(x, y, z); return 2.0 * (a == 2u ? z : a == 1u ? y : x); }
#define OP0(x, y, z) isa_id(x, y, z)
#define OP1(x, y, z) isa_sc(x, y, z)
#define OP2(x, y, z) isa_tc(x, y, z)
#define OP3(x, y, z) isa_ma(x, y, z)
#else
#define OP0(x, y, z) mad(x, y, z)
#define OP1(x, y, z) mad(x, y, z + 1.0)
#define OP2(x, y, z) mad(x, y, z + 2.0)
#define OP3(x, y, z) mad(x, y, z + 4.0)
#endif

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = input[id.x], other = input[id.x + 2048];
    // the bench's inputs are mostly small numbers (and 0 past its 4,096 elements): hashed with the thread index, so that
    // every operand class reaches every position and the forced ties below hit a fifth of the threads
    uint h0 = mix(id.x * 2654435761u + bits), h1 = mix(h0 ^ other), h2 = mix(h1 + 0x9e3779b9u);
    float x = asfloat(pick(h0 % 12, h1)), y = asfloat(pick((h0 >> 8) % 12, h2)), z = asfloat(pick((h0 >> 16) % 12, h1 ^ h2));
    // operands from a known class so that ties occur often; and now and then the same magnitude with another sign (sign
    // bits set as integers: a float multiply by -1 / 1 would put the host's canonical NaN in place of the console's
    // payload before the cube instructions see it)
    if ((h2 >> 4) % 5 == 0) y = asfloat((asuint(x) & 0x7fffffffu) | ((h2 << 31) & 0x80000000u));
    if ((h2 >> 12) % 5 == 0) z = asfloat((asuint(y) & 0x7fffffffu) | ((h2 << 30) & 0x80000000u));
    uint4 r = uint4(asuint(OP0(x, y, z)), asuint(OP1(x, y, z)), asuint(OP2(x, y, z)), asuint(OP3(x, y, z)));
    output.Store4(id.x * 16, r);
}
