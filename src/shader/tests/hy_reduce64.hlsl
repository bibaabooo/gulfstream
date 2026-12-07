// own test (README.md 11.9): wave operations in groups of 64 threads, 64 console lanes per wave (hybrid\reduce.hlsli)
// dispatch 64 1 1
#define T 64u
#define XW 64u
#include "hybrid/reduce.hlsli"
