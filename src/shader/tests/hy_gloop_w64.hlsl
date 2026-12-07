// own test (README.md 11.16): barriers and wave operations in one loop, groups of 64 threads, 32 console lanes per wave
// dispatch 64 1 1
// console -D__XBOX_ENABLE_WAVE32=1
#define T 64u
#define XW 32u
#include "hybrid/gloop.hlsli"
