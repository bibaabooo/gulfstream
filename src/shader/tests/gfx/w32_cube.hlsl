// own graphics test: cube.hlsl compiled as a 32-lane pixel program (-D__XBOX_ENABLE_WAVE32=1)
// console -D__XBOX_ENABLE_WAVE32=1
// gfx --srv cube,cubea --samplers lin,point,pml --targets f,f,f,f
#include "cube.hlsl"
