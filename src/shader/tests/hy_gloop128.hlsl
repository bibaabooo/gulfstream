// own test (README.md 11.16): barriers and wave operations in one loop, groups of 128 threads, 64 console lanes per wave
// dispatch 32 1 1
#define T 128u
#define XW 64u
#include "hybrid/gloop.hlsli"
