// own test (README.md 11.9): wave operations in groups of 1024 threads, 64 console lanes per wave (hybrid\reduce.hlsli)
// dispatch 4 1 1
#define T 1024u
#define XW 64u
#include "hybrid/reduce.hlsli"
