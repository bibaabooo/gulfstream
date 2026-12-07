// d3d12_xs: what our table functions cost, per call, per thread, from the first frame.
//
// XS_SET(table, member, function) puts a function into a table through a wrapper that reads the time-stamp counter
// before and after it and adds the difference and one call to the calling thread's own counters for that table
// slot (plain integers in thread-local memory: no lock, no atomic). The report (log_costs: at each XL_D3D_STATS
// interval and at unload) prints, per thread, the time inside our functions per frame and the costliest slots with
// their time per call. The time includes the host's own function that ours calls; that is the cost a title's call
// has on that thread.
//
// What the measurement itself costs: two RDTSC, a thread-local read and two additions per call. In xstest it is not
// separable from the noise of a frame (0.13 against 0.15 ms per unpaced frame of 22 calls, the slower one WITHOUT
// timing). XL_D3D_TIMING=0 puts the bare functions into the tables instead. A function that serves two slots is
// counted under the slot it was put into last.
#pragma once
#include "xs.h"

#include <type_traits>

namespace xs {

enum { kCostTables = 16, kCostSlots = 160 };
struct ThreadCost {
    struct Slot { uint64_t ticks, calls; };
    Slot slot[kCostTables][kCostSlots];
    Slot reported[kCostTables][kCostSlots];   // what the last report saw (reports print differences)
    ThreadCost* next;
    DWORD thread;
};
ThreadCost* thread_cost_new();
extern bool g_timing;
void cost_init();
void log_costs(const char* why);
double tsc_ms(uint64_t ticks);   // time-stamp counter ticks to milliseconds

inline thread_local ThreadCost* t_cost;
inline ThreadCost::Slot* cost_slot(int table, int slot) {
    ThreadCost* cost = t_cost;
    if (!cost) {
        cost = t_cost = thread_cost_new();
    }
    return &cost->slot[table][slot];
}

struct ProfileScope {
    uint64_t cycles, ticks;
    bool deserialize;
    explicit ProfileScope(bool deserialize);
    ~ProfileScope();
};
void profile_stop();
template <auto F> struct Timed;
template <class R, class... A, R (D3DAPI* F)(A...)> struct Timed<F> {
    static inline int table, slot;
    static inline bool deserialize;
    static R D3DAPI call(A... a) {
        const uint64_t from = __rdtsc();
        if constexpr (std::is_void_v<R>) {
            F(a...);
            ThreadCost::Slot* s = cost_slot(table, slot);
            s->ticks += __rdtsc() - from;
            s->calls++;
        } else {
            R r = F(a...);
            ThreadCost::Slot* s = cost_slot(table, slot);
            s->ticks += __rdtsc() - from;
            s->calls++;
            return r;
        }
    }
    static R D3DAPI profiled(A... a) {
        ProfileScope scope(deserialize);
        return call(a...);
    }
    static auto bind(int table_id, size_t slot_index) -> R (D3DAPI*)(A...) {
        if (!g_timing || slot_index >= kCostSlots) {
            return F;
        }
        table = table_id;
        slot = (int)slot_index;
        if (g_world_profile) {
            deserialize = table_id == 2 && slot_index == offsetof(D3D12Device_Function_Table, DeserializeGraphicsPipelineStateX) / sizeof(void*);
            return &profiled;
        }
        return &call;
    }
};

}  // namespace xs

// `table` is the whole table object (its address is slot 0), `id` its number in todo_tables (for the names).
#define XS_SET(id, table, member, function) \
    (member) = xs::Timed<function>::bind(id, (size_t)((void**)&(member) - (void**)&(table)))
