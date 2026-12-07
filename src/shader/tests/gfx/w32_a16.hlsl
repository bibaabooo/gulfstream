// own graphics test: a16.hlsl compiled as a 32-lane pixel program (-D__XBOX_ENABLE_WAVE32=1; the title has 447 such packets)
// console -enable-16bit-types -D__XBOX_ENABLE_WAVE32=1
// gfx --srv 2d,2darray --samplers lin,point --targets f,f
#include "a16.hlsl"
