// own test (README.md 11.9): wave operations in groups of 16 threads, 32 console lanes per wave (hybrid\reduce.hlsli)
// dispatch 256 1 1
// console -D__XBOX_ENABLE_WAVE32=1
#define T 16u
#define XW 32u
#include "hybrid/reduce.hlsli"
