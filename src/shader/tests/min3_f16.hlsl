// target cs_6_2
// console -enable-16bit-types
// gpu --raw u0
// patch-native 178:D7540001:D7510001
// patch-offline 124:D7540002:D7510002
RWStructuredBuffer<uint> output : register(u0);

uint pick(uint k, uint a0, uint a1, uint a2, uint a3, uint a4, uint a5, uint a6, uint a7) {
    const bool odd = (k & 1u) != 0u;
    const bool second = (k & 2u) != 0u;
    return (k & 4u) != 0u ? (second ? (odd ? a7 : a6) : (odd ? a5 : a4))
                          : (second ? (odd ? a3 : a2) : (odd ? a1 : a0));
}

[RootSignature("DescriptorTable(UAV(u0))")]
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    const uint k = id.x & 7;
#ifdef XL_HOST
    // Results are the original half-precision encodings, including the NaN payload.
#ifdef XL_MAX3
    const uint expected[8] = {0x3c00, 0x0000, 0x3c00, 0x4000, 0x7e55, 0x4000, 0x7c00, 0x0000};
#elif defined(XL_CLAMP3)
    const uint expected[8] = {0x0000, 0x0000, 0x0001, 0x0000, 0x3c00, 0x3c00, 0x0000, 0x0000};
#else
    const uint expected[8] = {0xc000, 0x8000, 0x0001, 0xbc00, 0x7e55, 0x3c00, 0xfc00, 0x8001};
#endif
    output[id.x] = expected[k];
#else
    const uint a = pick(k, 0x3c00, 0x8000, 0x0001, 0x7e06, 0x7f16, 0x3c00, 0x7c00, 0x8001);
    const uint b = pick(k, 0xc000, 0x0000, 0x3c00, 0xbc00, 0xfe88, 0x4000, 0xfc00, 0x0000);
#ifdef XL_CLAMP3
    const uint c = pick(k, 0x3800, 0x0000, 0x3a55, 0x4000, 0x4400, 0x7c42, 0x3c00, 0x0000);
#else
    const uint c = pick(k, 0x3800, 0x0000, 0x3a55, 0x4000, 0x7e55, 0x7c42, 0x3c00, 0x0000);
#endif
    float16_t fa = asfloat16((uint16_t)a);
    float16_t fb = asfloat16((uint16_t)b);
    float16_t fc = asfloat16((uint16_t)c);
    // The checked cook patch changes V_MAX3_F16 to the same-size V_MIN3_F16.
    output[id.x] = (uint)asuint16(max(max(fa, fb), fc));
#endif
}
