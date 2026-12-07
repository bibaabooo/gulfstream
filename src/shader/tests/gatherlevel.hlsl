// gatherlevel.hlsli on an R32_FLOAT texture, red channel (the title's hierarchical depth culling form).
// dispatch 64 1 1
// gpu --sample-t1 --gather-levels 41
#define XL_GATHER GatherRed
#define XL_XGATHER XB_GatherLevelRed
#include "gatherlevel.hlsli"
