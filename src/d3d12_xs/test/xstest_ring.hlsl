#if defined(XL_RING_WIDE)
// xstest --ring case 9c (eitaint, audit S1 of eifix): a second program of case 9's signature (a table declared with 8
// UAVs) that reads entry 5, so that the signature's read span (6) is longer than a table cut at the heap's end. Built
// only to widen the signature; never dispatched.
RWByteAddressBuffer far_uav : register(u5);
cbuffer Constants : register(b0) { uint value; uint second; };
[RootSignature("DescriptorTable(UAV(u0,numDescriptors=8)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(64, 1, 1)] void ring_wide_cs(uint3 id : SV_DispatchThreadID) {
    far_uav.Store(id.x * 4, value + second);
}
#elif defined(XL_VOLUME_CHANNEL)
RWTexture3D<uint> volume : register(u0);
RWByteAddressBuffer witness : register(u1);
cbuffer Constants : register(b0) { uint token; uint coordinate; };
[RootSignature("DescriptorTable(UAV(u0,numDescriptors=2)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(1, 1, 1)] void volume_cs() {
    volume[uint3(coordinate, coordinate, coordinate)] = token;
    witness.Store(0, token);
}
#elif defined(XL_TYPED_OUTPUTS)
// xstest --ring check 9: the signature of outputs_cs, table 1's third entry stored typed (no raw alias wanted).
RWByteAddressBuffer plain : register(u0);
RWBuffer<uint> typed_words : register(u3);
cbuffer Constants : register(b0) { uint value; uint count; };
[RootSignature("DescriptorTable(UAV(u0)),DescriptorTable(UAV(u1,numDescriptors=3)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(8, 1, 1)] void typed_cs(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i >= count) return;
    typed_words[i] += 0x700 + i;
    plain.Store(i * 4, 0x700 + i);
}
#elif defined(XL_RAW_OUTPUTS)
// xstest --ring check 9 (xstest_ring.cpp): one raw output in table 0 and three in table 1, which the test binds as a
// structured view of 32-byte elements, a structured view of 16-byte elements and an R32_UINT view, the bindings of the
// title's compute program d639cccd115c67e0. Each thread reads and writes one word of each, at element offsets.
struct Element32 { uint w[8]; };
RWByteAddressBuffer plain : register(u0);
RWStructuredBuffer<Element32> wide : register(u1);
RWStructuredBuffer<uint4> narrow : register(u2);
RWByteAddressBuffer words : register(u3);
cbuffer Constants : register(b0) { uint value; uint count; };
[RootSignature("DescriptorTable(UAV(u0)),DescriptorTable(UAV(u1,numDescriptors=3)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(8, 1, 1)] void outputs_cs(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i >= count) return;
    wide[i].w[(i * 3) & 7] += value + i;
    narrow[i].y = narrow[i].y * 2 + value;
    words.Store(i * 4, words.Load(i * 4) ^ (value + i));
    plain.Store(i * 4, value + 0x100 + i);
}
#elif defined(XL_RAW_OUTPUTS6)
// xstest --raw-outputs case 11 (finalpic): one raw output in table 0 and six in table 1, the shape of the title's
// compute 3974114b949091ad (five typed R32_UINT views of tile lists and a counter on raw outputs of one table). Every
// thread reads and writes one word of each table 1 output, a different function per output.
RWByteAddressBuffer plain : register(u0);
RWByteAddressBuffer o1 : register(u1);
RWByteAddressBuffer o2 : register(u2);
RWByteAddressBuffer o3 : register(u3);
RWByteAddressBuffer o4 : register(u4);
RWByteAddressBuffer o5 : register(u5);
RWByteAddressBuffer o6 : register(u6);
cbuffer Constants : register(b0) { uint value; uint count; };
[RootSignature("DescriptorTable(UAV(u0)),DescriptorTable(UAV(u1,numDescriptors=6)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(8, 1, 1)] void outputs6_cs(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i >= count) return;
    const uint a = i * 4;
    o1.Store(a, o1.Load(a) ^ (value + i));
    o2.Store(a, o2.Load(a) + value + 2 * i);
    o3.Store(a, o3.Load(a) * 3 + value);
    o4.Store(a, (o4.Load(a) << 1) ^ value ^ i);
    o5.Store(a, o5.Load(a) - value - i);
    o6.Store(a, ~o6.Load(a) + i);
    plain.Store(a, value + 0x200 + i);
}
#elif defined(XL_TYPED_REFERENCE)
RWBuffer<uint> words : register(u0, space100);
cbuffer Constants : register(b0, space101) { uint index; uint increment; };
[numthreads(1, 1, 1)] void typed_atomic_cs() {
    uint previous;
    InterlockedAdd(words[index], increment, previous);
    words[index + 1] = previous;
}
#else
// The kernel of `xstest --ring` (xstest_ring.cpp): host DXIL declared by the binding rule (src\shader\xs_rootsig.h):
// root parameter 0 is a table (entry k at register k, space 100), parameter 1 two root constants (b0, space 101).
// Every thread stores `value` through the table's first UAV, and value + 0x8000 through its second when `second`.
#ifdef XL_CONSOLE
RWByteAddressBuffer first_uav : register(u0);
RWByteAddressBuffer second_uav : register(u1);
#define XL_STORE(b, a, v) b.Store(a, v)
cbuffer Constants : register(b0) {
#else
// (host DXIL reads the module's views as the translations do: dword views, translator 118)
RWStructuredBuffer<uint> first_uav : register(u0, space100);
RWStructuredBuffer<uint> second_uav : register(u1, space100);
#define XL_STORE(b, a, v) b[(a) >> 2] = (v)
cbuffer Constants : register(b0, space101) {
#endif
    uint value;
    uint second;
};
#ifdef XL_CONSOLE
[RootSignature("DescriptorTable(UAV(u0,numDescriptors=2)),RootConstants(num32BitConstants=2,b0)")]
#endif
[numthreads(64, 1, 1)] void ring_cs(uint3 id : SV_DispatchThreadID) {
    XL_STORE(first_uav, id.x * 4, value);
    if (second != 0) {
        XL_STORE(second_uav, id.x * 4, value + 0x8000);
    }
}

#ifdef XL_CONSOLE
[RootSignature("DescriptorTable(UAV(u0,numDescriptors=2)),RootConstants(num32BitConstants=2,b0)")]
[numthreads(1, 1, 1)] void atomic_cs() {
    uint previous;
    first_uav.InterlockedAdd(value * 4, second, previous);
    first_uav.Store((value + 1) * 4, previous);
}
#endif
#endif
