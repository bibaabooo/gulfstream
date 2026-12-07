// own graphics test: undefmerge.hlsl as a 32-lane pixel program, with the title's wave32 form of the merge (ps
// 136908e8ff5d3d88 +0x304): P = s42 is a 32-bit uniform mask on the narrowing arm (s_mov_b32 s42, 0) and any number on
// the others, and D is used as EXEC = L & ~(~D) after s_mov_b32 exec_lo, L:
//   +0xa8  MERGE: s_andn2_b32 s40, s42, exec_lo; s_and_b32 s43, vcc_lo, exec_lo; s_or_b32 s40, s40, s43
//   +0xb4  s_mov_b32 exec_lo, s8 (L); s_not_b32 s40, s40; s_andn2_b32 exec_lo, exec_lo, s40;
//          s_mov_b32 s8, exec_lo (the live mask for the export); s_cbranch_execz (all discarded)
// (the arms as in undefmerge.hlsl, 32-bit forms). _m1 / _m0: modes 1 and 0.
// console -D__XBOX_ENABLE_WAVE32=1
// offline only
// cook patch=ps:0x80:BF850003:BF07820A,ps:0x84:D5010007:BF840008,ps:0x88:01A90280:BF07810A,ps:0x8c:BF820016:BF850005,ps:0x90:BF07830A:BEAA0380,ps:0x94:BF850031:BE893C6A,ps:0x98:D5010007:BF880003,ps:0x9c:01A90280:7C0204F0,ps:0xa0:8900C16A:BF820001,ps:0xa4:BE813C00:BEEA03C1,ps:0xa8:BF88000D:8A287E2A,ps:0xac:BF800000:872B7E6A,ps:0xb0:360C0CBF:88282B28,ps:0xb4:360E0ABF:BEFE0308,ps:0xb8:BF8CC07F:BEA80728,ps:0xbc:F0001308:8A7E287E,ps:0xc0:00040606:BE88037E,ps:0xc4:BF8C3F70:BF880030,ps:0xc8:7C0A0C80:BF800000,ps:0xcc:D4060000:BF800000,ps:0xd0:00020507:BF800000,ps:0xd4:8700006A:BF800000,ps:0xd8:D5010007:BF800000,ps:0xdc:00010280:BF800000,ps:0xe0:BEFE0301:BF800000,ps:0xe8:BE80037E:BF800000,ps:0xec:7DA40E80:BF800000,ps:0xf0:8A087E08:BF800000,ps:0xf4:BF840024:BF800000,ps:0xf8:BE810908:BF800000,ps:0xfc:877E0100:BF800000
// gfx --srv 2d --samplers lin --targets f --consts 2,165
#include "undefmerge.hlsl"
