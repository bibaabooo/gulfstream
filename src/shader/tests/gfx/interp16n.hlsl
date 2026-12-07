// own graphics test: interp16.hlsl with the f16 rounding left at the float mode's "nearest even" (the title's programs
// interpolate halves that way: s_round_mode "toward zero" comes only after their interpolation). The cook replaces
// the SDK compiler's s_setreg of the rounding mode by s_nop; the host reference rounds with its own (half).
// offline only (the containers' 16-bit interpolation is not translated: the pair path refuses it)
// console -enable-16bit-types
// gfx --targets f,f
// cook psround=keep
#define XL_RNE 1
#include "interp16.hlsl"
