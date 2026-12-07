// Save the first root predicate as an integer in VCC_LO, compare with one,
// then keep the all-bits result in VCC_HI across a vector compare writing VCC_LO.
// Three later mask operations consume VCC_HI in both operand positions.
// console -D__XBOX_ENABLE_WAVE32=1
// cook patch=ps:0x18:BFA00003:8700830A,ps:0x20:8700830A:BEEA03FD,ps:0x2c:BF078000:BF06816A,ps:0x34:8505807E:856B80C1,ps:0x80:87070205:8707026B,ps:0x8c:87010501:87016B01,ps:0xbc:87080500:87086B00
// gfx --targets f,f --consts 5,8
#include "umask.hlsl"
