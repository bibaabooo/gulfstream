// gatherlevel.hlsli on an R8G8B8A8_UNORM texture, alpha channel (format conversion, channel select, the border colours'
// alpha: transparent black 0, opaque white and opaque black 1).
// dispatch 64 1 1
// gpu --sample-t1 --gather-levels 28
#define XL_GATHER GatherAlpha
#define XL_XGATHER XB_GatherLevelAlpha
#include "gatherlevel.hlsli"
