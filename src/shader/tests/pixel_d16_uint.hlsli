// Independent pixel oracle: a unique packed half value at every covered pixel.
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT),RootConstants(num32BitConstants=4,b0),DescriptorTable(UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE))"
struct VSOut { float4 pos: SV_Position; };
[RootSignature(RS)]
VSOut vs(float3 position: POSITION) { VSOut o; o.pos=float4(position,1); return o; }
RWBuffer<uint4> U:register(u0);
[RootSignature(RS)]
float4 ps(VSOut i):SV_Target0 {
    uint2 p=uint2(i.pos.xy);
#ifdef XL_WRONG_D16
    U[p.x+256u*p.y]=uint4(0xf181,0xa596,0x7531,0x1234);
#else
    U[p.x+256u*p.y]=uint4(0xf180,0xa596,0x7531,0x1234);
#endif
    return 0.5.xxxx;
}

