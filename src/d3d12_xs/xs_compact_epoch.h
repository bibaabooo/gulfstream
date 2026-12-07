#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace xs::vram {
// The destination is at least as full as the source. Equal fractions use a
// stable block order, so equal-fill islands can consolidate. A successful
// move strictly increases sum(used^2 / capacity), also when fractions were
// equal; the order cannot create a back-and-forth cycle.
inline bool fuller_than(uint64_t used_a, uint64_t size_a, uint32_t a,
                        uint64_t used_b, uint64_t size_b, uint32_t b) {
    const uint64_t lhs=used_a*size_b, rhs=used_b*size_a;
    return lhs>rhs || (lhs==rhs && a<b);
}
// Under the texture allocator lock. A source whose complete evacuation
// attempt found no contiguous destination is not retried until a real
// placement/release changes the topology. It can still be a destination.
template<std::size_t N> struct NoFitEpoch {
    uint64_t layout = 1, selected = 0, no_fit[N] = {};
    void changed() {
        if (++layout == 0) { // wrap cannot resurrect an older failed mark
            std::fill_n(no_fit, N, uint64_t(0));
            layout = 1;
        }
    }
    void start() { selected = layout; }
    bool skip(uint32_t block) const { return block < N && no_fit[block] == layout; }
    void finish(uint32_t block, bool complete_no_fit) {
        if (complete_no_fit && block < N && selected == layout) no_fit[block] = layout;
    }
};
}