// d3d12_xs: what the module's own tests may look at (exports in d3d12_xs.def; xstest --barriers / --sync use them).
// Plain C types only: the test title is compiled against the console header, the module against the host's.
// Nothing here costs anything while no test asks: the barrier log is one byte compare per host barrier call.
#pragma once
#include <stdint.h>

// One barrier as it went to the host (XsTestBarrierLog(1) first). kind: 1 legacy transition, 2 legacy UAV, 3 legacy
// aliasing, 4 global, 5 buffer, 6 texture. For legacy transitions `before`/`after` are states, else the sync and
// access fields are the enhanced barrier's and `layout_*` the texture's layouts.
struct XsBarrierRecord {
    uint32_t kind;
    uint32_t list_type;                 // the console list type (0 direct, 2 compute, 3 copy)
    uint32_t sync_before, sync_after;
    uint32_t access_before, access_after;
    int32_t layout_before, layout_after;
    uint32_t state_before, state_after;
    uint32_t flags;
    uint32_t subresource;
    uint32_t part;                      // the host list of a list cut at a wait it went into (0: the first; xs_cut.cpp)
    void* resource;                     // the host resource
};

extern "C" {
// A counter by name (XsTestCounter("names") logs the names it knows); ~0 for a name it does not know.
uint64_t XsTestCounter(const char* name);
// Host debug-layer messages seen so far (XL_D3D_DEBUG=1); `index` < count: its id, text copied into `text`.
uint32_t XsTestMessageCount();
int XsTestMessage(uint32_t index, char* text, uint32_t size);
// The barriers the module gives the host from now on are kept (at most 1024) until read.
void XsTestBarrierLog(int on);
uint32_t XsTestBarriers(XsBarrierRecord* out, uint32_t max);
// The host resource behind a resource of the title (for comparing XsBarrierRecord::resource).
void* XsTestHostResource(void* resource);
// A frame point as a present takes one (and the frame count + 1), without a screen.
void XsTestFramePoint();
// The host descriptor bytes behind a title's CBV/SRV/UAV handle (at most `bytes`); returns how many were copied.
uint32_t XsTestHostDescriptor(uintptr_t title_handle, void* out, uint32_t bytes);
// xstest --desc: the d16 bits proven for an entry now; the same with its host bytes from one publication (~0u: it moved
// meanwhile); stalls of the title's buffer UAV writes after their begin and before their end (us, 0: none).
uint32_t XsTestDescriptorD16Bits(uintptr_t title_handle);
uint32_t XsTestD16Snapshot(uintptr_t title_handle, void* out, uint32_t bytes);
void XsTestWriteStall(uint32_t begin_us, uint32_t end_us);
// With XL_TEST_COPY_STALL_US enabled, run once on this thread after the next guest host copy, before validation.
void XsTestAfterGuestCopy(void (*step)(void*), void* context);
// xstest --volume-race (vol32 audit S1 / S2): run `step` once on this thread inside the next typed view check, at point 1
// between its ExactStore and Unorm8 reads of a volume word, at point 2 between its first and second pass.
void XsTestTypedViewsStep(unsigned point, void (*step)(void*), void* context);
// xstest --raw-outputs case 10: an entry's raw alias kind (RawUav); its host bytes when it is an alias. -1: no entry.
int XsTestAliasDescriptor(uintptr_t title_handle, void* out, uint32_t bytes);
}
