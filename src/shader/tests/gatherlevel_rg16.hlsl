// gatherlevel.hlsli on an R16G16_FLOAT texture, green channel (a half widened to float; the border colours' green:
// transparent and opaque black 0, opaque white 1).
// dispatch 64 1 1
// gpu --sample-t1 --gather-levels 34
#define XL_GATHER GatherGreen
#define XL_XGATHER XB_GatherLevelGreen
#include "gatherlevel.hlsli"
