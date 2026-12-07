// The sampler descriptor spans s104 through s107. Its third word is a literal in wave32 VCC_LO.
// console -D__XBOX_ENABLE_WAVE32=1
// cook nostatic=1 patch=ps:0xf0:BE9A03FF:BEEA03FF,ps:0xf8:BE9903FF:BEE903FF,ps:0x100:B0183618:B0683618,ps:0x104:BE9B0B81:BEEB0B81,ps:0x11c:00C00808:03400808
// gfx --srv 2d,r32 --targets f,f
#include "samplers.hlsl"
