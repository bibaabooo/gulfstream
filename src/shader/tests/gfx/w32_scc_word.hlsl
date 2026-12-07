// Wave32 VCC_HI holds the number 0 or 1. Move the first root bit test into
// the prefetch slot, save its SCC and compare the saved word with exactly 1.
// console -D__XBOX_ENABLE_WAVE32=1
// cook patch=ps:0x18:BFA00003:8700830A,ps:0x20:8700830A:BEEB03FD,ps:0x2c:BF078000:BF06816B
// gfx --targets f,f --consts 5,8
#include "umask.hlsl"
