// own graphics test: an immediate (static) sampler whose hardware words the code builds in s[104:107], the last two in
// VCC (the title's vertex and compute programs park constants there: `s_movk_i32 s104`, `s_bfm_b32 s105`,
// `s_mov_b64 vcc, lit`; 198 pipelines were refused for "a lane mask" in a sampler word). samplers.hlsl as an offline
// pipeline with the cook's nostatic=1 (samplers by their words), and patch= moving the fourth sampler's words from
// s[24:27] to s104, s105 and VCC (s_movk_i32, s_mov_b32 with a literal, s_mov_b64 vcc with a literal, then s_brev_b32
// vcc_hi) and the sample's sampler operand to s[104:107]. The pair runs the unpatched code (proven before). vccsamp32:
// the same with s_mov_b32 vcc_lo instead of s_mov_b64.
// cook nostatic=1 patch=ps:0xf0:BE9A03FF:BEEA04FF,ps:0xf8:BE9903FF:BEE903FF,ps:0x100:B0183618:B0683618,ps:0x104:BE9B0B81:BEEB0B81,ps:0x11c:00C00808:03400808
// gfx --srv 2d,r32 --targets f,f
#include "samplers.hlsl"
