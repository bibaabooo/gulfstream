// xcrdapi: the swizzle stage of the console's decompression unit (DSTORAGE_REQUEST_OPTIONS::SwizzleMode).
//
// What the stage does, from the SDK's description of the shuffle formats (docs: directstorage-shuffles.md) and the
// SDK sample's fix-up shaders: content prepared with XGShuffleTextureBufferForDirectStorage lies on disk grouped by
// stream over the WHOLE buffer (all first endpoints, then all second endpoints, then all indices, ...). The stage
// writes it out in groups of 16 or 32 KiB, each group holding its share of every stream, in stream order; a
// compute shader of the title then rebuilds the BCn blocks inside each group. So the stage is a block transpose:
// input [stream][group][chunk] -> output [group][stream][chunk], with these chunk sizes per stream:
//   1 4K_4K_8K           (BC1)  4, 4, 8 KiB            group 16 KiB
//   2 4K_4K_24K          (BC4)  4, 4, 24 KiB           group 32 KiB
//   3 4K_12K_4K_4K_8K    (BC3)  4, 12, 4, 4, 8 KiB     group 32 KiB
//   4 4K_12K_4K_12K      (BC5)  4, 12, 4, 12 KiB       group 32 KiB
// XGShuffleTextureBufferForDirectStorage is the content side (the transform before compression), not this stage;
// the tests use it as the oracle: XGShuffle(fixup(swizzle(S))) must give S back.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace xl_swizzle {

enum Result : int { Ok = 0, BadMode, BadAlignment };

// Bytes of one output group of `mode` (0 for a mode that is not one).
size_t group_bytes(unsigned mode);

// `in` and `out` must not overlap; `size` must be a multiple of the group size.
Result apply(unsigned mode, const uint8_t* in, uint8_t* out, size_t size);

}  // namespace xl_swizzle
