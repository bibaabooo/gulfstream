// xcrdapi: the swizzle stage (see swizzle.h).
#include "swizzle.h"
#include <string.h>

namespace xl_swizzle {
namespace {

struct Mode {
    unsigned streams;
    uint32_t chunk[5];  // bytes of each stream in one group
    uint32_t group;
};
const Mode kModes[5] = {
    {0, {}, 0},
    {3, {4096, 4096, 8192}, 16384},
    {3, {4096, 4096, 24576}, 32768},
    {5, {4096, 12288, 4096, 4096, 8192}, 32768},
    {4, {4096, 12288, 4096, 12288}, 32768},
};

}  // namespace

size_t group_bytes(unsigned mode) { return mode >= 1 && mode <= 4 ? kModes[mode].group : 0; }

Result apply(unsigned mode, const uint8_t* in, uint8_t* out, size_t size) {
    if (mode < 1 || mode > 4) return BadMode;
    const Mode& m = kModes[mode];
    if (size % m.group) return BadAlignment;
    const size_t groups = size / m.group;
    size_t prefix = 0;  // offset of the stream inside a group
    for (unsigned s = 0; s < m.streams; ++s) {
        const size_t chunk = m.chunk[s];
        const uint8_t* from = in + prefix * groups;  // stream s starts at its share of the whole buffer
        uint8_t* to = out + prefix;
        for (size_t g = 0; g < groups; ++g) {
            memcpy(to, from, chunk);
            from += chunk;
            to += m.group;
        }
        prefix += chunk;
    }
    return Ok;
}

}  // namespace xl_swizzle
