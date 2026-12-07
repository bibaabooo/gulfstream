// target cs_6_2
// console -enable-16bit-types
// gpu --raw u0
// patch-native 178:D7540001:D7518001
// patch-offline 124:D7540002:D7518002
#define XL_CLAMP3
#include "min3_f16.hlsl"
