// refuse-ps whole-wave section
// own graphics test: wavequad.hlsl with the title's wave64 network written over the first reduction (WaveActiveBitOr)
// by the cook's patch= (offline only): quad_perm:[1,0,3,2] fi:1, quad_perm:[2,3,0,1] fi:1, row_half_mirror fi:1,
// row_mirror fi:1 (the title's controls, ps 01be3cad8b7c2295 +0x270c) instead of the SDK compiler's dpp8 steps and
// row_mirror bound_ctrl:1; then v_readlane of lane 0, the scalar ORed into every lane, the restoring move, and
// v_readlane of lane 63 AFTER it (the title reads lane 63 outside the section). Same result, so the same reference.
// offline only
// cook patch=ps:0x108:380808E9:380808FA,ps:0x10c:DE54C104:FF04B104,ps:0x110:380808E9:380808FA,ps:0x114:93601204:FF044E04,ps:0x118:380808E9:380808FA,ps:0x11c:00092404:FF054104,ps:0x124:FF094004:FF054004,ps:0x138:00014104:00010104,ps:0x140:D760000E:BEFE040C,ps:0x144:00010104:D760000E,ps:0x148:BEFE040C:00017F04
// gfx --srv 2d --samplers lin --targets u,u,f
#include "wavequad.hlsl"
