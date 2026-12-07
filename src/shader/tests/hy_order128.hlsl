// own test (README.md 11.9): order, groups of 128 threads, 64 console lanes per wave (hybrid$K.hlsli)
// dispatch 32 1 1
#define T 128u
#define XW 64u
#include "hybrid/order.hlsli"
