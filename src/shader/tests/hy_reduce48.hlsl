// own test (README.md 11.9): wave operations in groups of 48 threads, 64 console lanes per wave (hybrid\reduce.hlsli)
// dispatch 85 1 1
#define T 48u
#define XW 64u
#include "hybrid/reduce.hlsli"
