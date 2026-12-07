// The alternate address expressions make the console compiler choose nonsequential VGPRs.
// console -enable-16bit-types -D__XBOX_ENABLE_WAVE32=1
// gfx --srv 3d,2darray --targets f,f
#define XL_A16_NSA
#include "load3d_a16.hlsl"
