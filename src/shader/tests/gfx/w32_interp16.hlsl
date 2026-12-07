// own graphics test: interp16.hlsl compiled as a 32-lane pixel program (-D__XBOX_ENABLE_WAVE32=1; the title has 447 such packets)
// console -enable-16bit-types -D__XBOX_ENABLE_WAVE32=1
// offline only (the containers' 16-bit interpolation is not translated: the pair path refuses it)
// gfx --targets f,f
#include "interp16.hlsl"
