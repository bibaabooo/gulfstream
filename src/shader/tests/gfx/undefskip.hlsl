// own graphics test (audit of translator 21): the undefined lane-mask merge with the title's NARROWING arm, which
// tests/gfx/undefmerge.hlsl does not have. In the title's prelude the arm that narrows EXEC assigns P behind a skip:
//   s_and_saveexec S, vcc; s_cbranch_execz RESTORE; s_andn2 S, S, exec; s_cbranch_scc1 SETP; s_mov D, 0; s_branch USE;
//   SETP: s_mov P, 0; RESTORE: s_mov exec, S; <the test in the lanes without vcc>; s_branch MERGE
// so P is undefined at the merge also when the wave took the execz skip (then EXEC is the whole saved mask, which
// holds L). The translator accepts that path by the trust of gives_way at RESTORE (an undefined register gives way to
// the uniform mask on an "EXEC empty" edge), not by a validity window: 494 of the 506 title pipelines that translator
// 21 added translate only with that trust. This test runs that shape on the GPU. Patch over the cooked program of
// undefmerge.hlsl (+0x80..+0xd4; vcc = bit test t at +0x7c, L = s[2:3], P = s[42:43], D = s[40:41], S = s[8:9]):
//   +0x80  s_cmp_lg_u32 s10, 2; s_cbranch_scc0 MERGE            mode 2: keep = t (P undefined, EXEC = wqm(L))
//   +0x88  s_cmp_lg_u32 s10, 1; s_cbranch_scc1 MODE0
//   +0x90  s_and_saveexec_b64 s[8:9], vcc; s_cbranch_execz RESTORE (skip: no lane has t, P not written)
//   +0x98  s_andn2_b64 s[8:9], s[8:9], exec; s_cbranch_scc1 SETP; s_mov_b64 s[40:41], 0; s_branch USE (every lane has t)
//   +0xa8  SETP: s_mov_b64 s[42:43], 0
//   +0xac  RESTORE: s_mov_b64 exec, s[8:9]; v_cmp_lt_f32 vcc, 0.5, v2; s_branch MERGE     mode 1: keep = !t && color.x > 0.5
//   +0xb8  MODE0: s_mov_b64 vcc, -1                                other modes: keep (P undefined)
//   +0xbc  MERGE: s_andn2_b64 s[40:41], s[42:43], exec; s_and_b64 s[42:43], vcc, exec; s_or_b64 s[40:41], s[40:41], s[42:43]
//   +0xc8  USE: s_not_b64 s[44:45], s[40:41]; s_andn2_b64 s[2:3], s[2:3], s[44:45]; s_wqm_b64 exec, s[2:3]; s_cbranch_execz
// Mode 1, bits 39 (t for (x ^ y) & 7 in {0, 1, 2, 5}): quads with t in every pixel (D = 0), in none (the skip) and mixed.
// (bits 165, as undefmerge uses, makes every quad mixed: in the quad model no execz edge is ever taken.) undefskip_m2: mode 2.
// offline only
// cook patch=ps:0x80:BF850003:BF07820A,ps:0x84:D5010007:BF84000D,ps:0x88:01A90280:BF07810A,ps:0x8c:BF820016:BF85000A,ps:0x90:BF07830A:BE88246A,ps:0x94:BF850031:BF880005,ps:0x98:D5010007:8A887E08,ps:0x9c:01A90280:BF850002,ps:0xa0:8980C16A:BEA80480,ps:0xa4:BE882400:BF820008,ps:0xa8:BF88000D:BEAA0480,ps:0xac:BF800000:BEFE0408,ps:0xb0:360C0CBF:7C0204F0,ps:0xb4:360E0ABF:BF820001,ps:0xb8:BF8CC07F:BEEA04C1,ps:0xbc:F0001308:8AA87E2A,ps:0xc0:00040606:87AA7E6A,ps:0xc4:BF8C3F70:88A82A28,ps:0xc8:7C0A0C80:BEAC0828,ps:0xcc:D4060000:8A822C02,ps:0xd0:00020507:BEFE0A02,ps:0xd4:8780006A:BF88002C,ps:0xd8:D5010007:BF800000,ps:0xdc:00010280:BF800000,ps:0xe0:BEFE0408:BF800000,ps:0xe8:BE80047E:BF800000,ps:0xec:7DA40E80:BF800000,ps:0xf0:8A827E02:BF800000,ps:0xf4:BF840024:BF800000,ps:0xf8:BE880A02:BF800000,ps:0xfc:87FE0800:BF800000
// gfx --srv 2d --samplers lin --targets f --consts 1,39
#define XL_UNDEFSKIP 1
#include "undefmerge.hlsl"
