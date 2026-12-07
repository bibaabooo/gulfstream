#ifdef TEST_PACKING
#define main unused_volume_kernel
#include "volume_class.auto.hlsl"
#undef main
#endif
ByteAddressBuffer inputs : register(t0);
RWTexture3D<float4> target : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
    float2 values = asfloat(inputs.Load2(8 * id.x));
    float4 value = float4(values.xxx, values.y);
#ifdef TEST_PACKING
    value = xl_unorm_1010102(value);
#endif
    target[uint3(id.x,0,0)] = value;
}
