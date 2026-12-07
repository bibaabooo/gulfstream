// target cs_6_2
// console -enable-16bit-types
// gpu --raw u0
// patch-native 17c:040E0501:0C0E0501
// patch-offline 128:041A0702:0C1A0702
#define XL_MAX3
#include "min3_f16.hlsl"
