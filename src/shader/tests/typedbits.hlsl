// gpu --typed 1 28
// own test program: a typed buffer of floats (an RGBA8_UNORM view on the bench) whose loaded values the code first
// tests as bits (an integer sign test, an equality with a bit pattern: the title's vertex programs do so with
// v_cmp_gt_i32 0, x and v_cmp_eq_i32 -1, x before their float arithmetic) and then, after a branch, uses as floats;
// a second load whose values go straight into float arithmetic. Bit tests say nothing about the channel type
// (translator 14 skips them; 13 took them as integer evidence and refused the program: "both as floats and as
// integers"), so the view is declared float4. (This GPU returns the same bits for a uint4 declaration on a float
// view, so the comparison cannot see the declaration; the device module checks it against the view, README 0.)
#define RS "DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0))"
StructuredBuffer<uint> A : register(t0);
Buffer<float4> T : register(t1);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 v = T[id.x];
    uint r;
    if (asint(v.w) < 0 || asuint(v.x) == 0xffffffffu) r = A[id.x];
    else r = asuint(v.y * v.z) ^ asuint(v.x + v.w);
    float4 w = T[id.x ^ 5u];
    O[id.x] = r + asuint(w.x * w.y);
}
