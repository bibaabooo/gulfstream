// own graphics test: mrt.hlsl compiled as a 32-lane pixel program (-D__XBOX_ENABLE_WAVE32=1; the title has 447 such packets)
// console -D__XBOX_ENABLE_WAVE32=1
// gfx --targets f,f,u --depth
#include "mrt.hlsl"
