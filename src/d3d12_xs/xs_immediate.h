#pragma once

#include "../shader/xshader.h"
#include <algorithm>
#include <array>

namespace xs {

constexpr uint32_t kImmediateHeapEntries = 1920;

// A published slot is immutable across submissions and closed-list replays.
struct ImmediateSlots {
    using Table = std::array<uint16_t, kImmediateTableSamplers>;
    std::array<uint16_t, kImmediateHeapEntries> states{};
    uint32_t used = 0;
    uint32_t high = 0;

    template<class Publish>
    uint16_t intern(const Table& table, Publish publish) {
        std::array<uint8_t, kImmediateTableSamplers> live{};
        uint32_t count = 0;
        for (uint32_t i = 0; i != table.size(); ++i)
            if (table[i]) live[count++] = (uint8_t)i;
        if (!count) return 0;

        uint32_t best = 0, cost = count + 1;
        const uint32_t last = (std::min)(high, kImmediateHeapEntries - kImmediateTableSamplers);
        for (uint32_t base = 0; base <= last; ++base) {
            uint32_t added = 0, i = 0;
            for (; i < count; ++i) {
                const uint32_t entry = live[i];
                const uint16_t old = states[base + entry];
                if (old && old != table[entry]) break;
                if (!old && ++added >= cost) break;
            }
            if (i != count) continue;
            if (!added) return (uint16_t)(base + 1);
            best = base;
            cost = added;
        }
        if (cost > count) return 0;

        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t entry = live[i], slot = best + entry;
            if (states[slot]) continue;
            publish(slot, table[entry]);
            states[slot] = table[entry];
            ++used;
            high = (std::max)(high, slot + 1);
        }
        return (uint16_t)(best + 1);
    }
};

} // namespace xs
