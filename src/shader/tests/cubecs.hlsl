// Cube maps in compute (translator 54): v_cubeid/sc/tc/ma_f32, v_rcp_f32 and the console compiler's 1.5 + sc / |2 ma|,
// then image_sample_lz / image_sample_l dim:CUBE, in the lane model and forced into the wave model (the title's
// compute programs sample cubes so, 56 of them in the wave model). t1 is a 16 x 16 R32_FLOAT cube with 5 levels whose
// texels differ per face and level (xshader_gputest --cube-t1).
// Even threads: directions whose projection is exact on the console (|major| a power of two, the other components
// multiples of |major| / 4 from -|major| to |major|: ties |x| = |y| = |z| on edges and corners among them, and -0);
// the reference samples the host's cube with the SAME direction, so face choice (the ISA's z, y, x order at ties, which
// is D3D's), signs and the coordinate mapping of the translation must agree with the host's own projection.
// Odd threads: directions with arbitrary bits; the reference repeats the console compiler's projection from the
// instruction set's definitions (README 10.6) and samples the host's cube on that face at those face coordinates.
// Point sampling at integer levels (s0), bilinear within a level (s1) and trilinear at fractional levels (s2), every
// sampler in every thread (four results a thread): the ACO cook then builds the immediate sampler words as constants
// (with s_bitreplicate_b64_b32 for the bit-doubled point/wrap words, folded at translation).
// The static samplers say maxAnisotropy=1, as the console's words do (MAX_ANISO_RATIO 0): with the root signature's
// default 16 the RTX 5080's trilinear result differs at some fractional levels although the filter is not anisotropic
// (measured: 11 of 1,024 trilinear samples, odd and even threads alike; the reference, not the translation, was off).
// dispatch 16 1 1
// gpu --cube-t1 --raw u0
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0)), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, maxAnisotropy=1), " \
           "StaticSampler(s1, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, maxAnisotropy=1), " \
           "StaticSampler(s2, filter=FILTER_MIN_MAG_MIP_LINEAR, maxAnisotropy=1)"
StructuredBuffer<uint> input : register(t0);
TextureCube<float> cube : register(t1);
SamplerState P : register(s0);
SamplerState B : register(s1);
SamplerState L : register(s2);
RWByteAddressBuffer output : register(u0);

#ifdef XL_HOST
// the instruction set's v_cube* and the console compiler's coordinates (v_rcp_f32, then an unfused multiply-add)
float3 console_dir(float3 d)
{
    float x = d.x, y = d.y, z = d.z, id, sc, tc, ma;
    if (abs(z) >= abs(x) && abs(z) >= abs(y)) { id = z < 0 ? 5 : 4; sc = z < 0 ? -x : x; tc = -y; ma = 2 * z; }
    else if (abs(y) >= abs(x)) { id = y < 0 ? 3 : 2; sc = x; tc = y < 0 ? -z : z; ma = 2 * y; }
    else { id = x < 0 ? 1 : 0; sc = x < 0 ? z : -z; tc = -y; ma = 2 * x; }
    precise float r = rcp(abs(ma));
    precise float ps = sc * r, pt = tc * r;
    precise float u = ps + 1.5, v = pt + 1.5;
    // the face's direction with major component 1 whose host projection is (u - 1, v - 1)
    float s = u * 2.0 - 3.0, t = v * 2.0 - 3.0;
    uint f = (uint)id;
    return f == 0u ? float3(1, -t, -s) : f == 1u ? float3(-1, -t, s) : f == 2u ? float3(s, 1, t) :
           f == 3u ? float3(s, -1, -t) : f == 4u ? float3(s, -t, 1) : float3(-s, -t, -1);
}
#define DIR(d) console_dir(d)
#else
#define DIR(d) (d)
#endif

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint bits = input[id.x], other = input[id.x + 2048];
    float3 d;
    if ((id.x & 1) == 0) {
        float m = exp2((float)((bits >> 2) % 5) - 2.0);
        uint f = (bits >> 5) % 6;
        float a = ((float)((bits >> 8) % 9) - 4.0) * 0.25 * m, b = ((float)((bits >> 12) % 9) - 4.0) * 0.25 * m;
        if (((bits >> 16) & 7) == 0) a = -0.0;
        float mj = (f & 1) ? -m : m;
        d = (f >> 1) == 0 ? float3(mj, a, b) : (f >> 1) == 1 ? float3(b, mj, a) : float3(a, b, mj);
    } else {
        // arbitrary bits: three floats in [-2, 2) with random mantissas
        d = float3(asfloat((other & 0x007fffffu) | 0x3f800000u) - 1.5, asfloat((bits & 0x007fffffu) | 0x3f800000u) - 1.5,
                   asfloat(((other ^ bits * 2654435761u) & 0x007fffffu) | 0x3f800000u) - 1.5) * 4.0;
    }
    // every sampler in every thread (a sampler chosen per thread would be data, not the constant words the title's
    // immediate samplers are: the ACO cook refuses that form), four results a thread
    float4 r;
    r.x = cube.SampleLevel(P, DIR(d), (float)((bits >> 20) % 5));
    r.y = cube.SampleLevel(B, DIR(d), 0);
    r.z = cube.SampleLevel(L, DIR(d), (float)((bits >> 20) & 31) * 0.137);
    r.w = cube.SampleLevel(B, DIR(d), 1.0);
    output.Store4(id.x * 16, asuint(r));
}
