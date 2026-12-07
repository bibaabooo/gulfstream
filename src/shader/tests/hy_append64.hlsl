// own test (README.md 11.18): appends from two nested per-lane loops (a6ddaf8cac41724f's shape), groups of one wave64
// dispatch 8 1 1
#define T 64u
#define XW 64u
#include "hybrid/append.hlsli"
