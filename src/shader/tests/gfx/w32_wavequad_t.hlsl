// refuse-ps whole-wave section
// own graphics test: w32_wavequad.hlsl with the title's wave32 network written over the first reduction by the cook's
// patch= (offline only; ps 5fd10f37f73e0650 +0x3284): quad_perm:[1,0,3,2] fi:1, quad_perm:[2,3,0,1] fi:1,
// row_half_mirror fi:1, row_mirror fi:1, v_permlanex16, the restoring move, then v_readlane of lane 31.
// console -D__XBOX_ENABLE_WAVE32=1
// offline only
// cook patch=ps:0x108:380808E9:380808FA,ps:0x10c:DE54C104:FF04B104,ps:0x110:380808E9:380808FA,ps:0x114:93601204:FF044E04,ps:0x118:380808E9:380808FA,ps:0x11c:00092404:FF054104,ps:0x124:FF094004:FF054004,ps:0x134:D760000C:BEFE030D,ps:0x138:00010104:D760000C,ps:0x13c:BEFE030D:00013F04
// gfx --srv 2d --samplers lin --targets u,u,f
#include "wavequad.hlsl"
