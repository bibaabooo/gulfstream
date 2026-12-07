// own test (README.md 11.9): loops, groups of 256 threads, 64 console lanes per wave (hybrid$K.hlsli)
// dispatch 16 1 1
#define T 256u
#define XW 64u
#include "hybrid/loops.hlsli"
