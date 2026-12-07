// target cs_6_2
// console -enable-16bit-types
// gpu --raw u0
// patch-native 218:D7540001:D7578101,21c:04120D0B:44120D0B
// patch-offline 204:D754000D:D757810D,208:040A1909:440A1909
#define XL_MED3_MODIFIERS
#include "med3_f16.hlsl"
