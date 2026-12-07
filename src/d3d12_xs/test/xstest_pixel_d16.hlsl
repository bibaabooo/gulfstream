// Console-cooked offline pixel shader: the raw input contains four packed
// half-words, not a floating-point operation. The runtime must authenticate
// the fixed buffer UAV at the draw and at submission.
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT),DescriptorTable(UAV(u0,numDescriptors=1,flags=DESCRIPTORS_VOLATILE),SRV(t0,numDescriptors=1,flags=DESCRIPTORS_VOLATILE))"
struct V { float4 pos:SV_Position; };
[RootSignature(RS)]
V vs_main(float3 p:POSITION) { V o; o.pos=float4(p,1); return o; }
RWBuffer<uint16_t4> packed:register(u0);
ByteAddressBuffer words:register(t0);
[RootSignature(RS)]
[earlydepthstencil]
float4 ps_main(V p):SV_Target0 {
    uint2 q=uint2(p.pos.xy);
    uint2 w=words.Load2(0);
    packed[q.x+64*q.y]=uint16_t4(w.x,w.x>>16,w.y,w.y>>16);
    return 1.0.xxxx;
}

