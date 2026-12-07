// own graphics test: tex.hlsl compiled as a 32-lane pixel program (-D__XBOX_ENABLE_WAVE32=1; the title has 447 such packets)
// console -D__XBOX_ENABLE_WAVE32=1
// gfx --srv 2d,2darray,r32,3d --samplers lin,point,cmp --consts 1,0 --targets f,f,f,f
#include "tex.hlsl"
