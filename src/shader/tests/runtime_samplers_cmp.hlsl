// Use the comparison slot in each lookup entry.
// dispatch 64 1 1
// console -D__XBOX_ENABLE_WAVE32=1
// patch-native 5c:F4280000:F4280600,74:89000100:89001918,80:89000200:89001A00,88:89000300:89001B00,d8:00020103:00C20103
// patch-offline 9c:F4280306:F4280606,a4:B0181012:BF800000,a8:92198C8C:BF800000,ac:BE9A04FF:BF800000,b0:14000000:BF800000,c4:890C0D0C:890C1918,c8:890C0E0C:890C1A0C,d4:04041E0C:0404360C
// gpu --sample-t1 --runtime-samplers --compare-runtime-samplers
#define XL_COMPARE 1
#include "runtime_samplers.hlsl"
