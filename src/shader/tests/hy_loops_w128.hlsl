// own test (README.md 11.9): loops, groups of 128 threads, 32 console lanes per wave (hybrid$K.hlsli)
// dispatch 32 1 1
// console -D__XBOX_ENABLE_WAVE32=1
#define T 128u
#define XW 32u
#include "hybrid/loops.hlsli"
