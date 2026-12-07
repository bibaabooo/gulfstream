// d3d12_xs: XL_OVERLAY, live statistics drawn into the back buffer right before Present (xs_overlay.cpp).
//
// XL_OVERLAY=1: on from the start; XL_OVERLAY=2: armed, off until the key; unset or 0: nothing exists, nothing is
// polled (the hot path pays one bool). F9 toggles (read with GetAsyncKeyState once per frame on the presenting thread,
// acted on only while the title's window is the foreground window). The interface names no Direct3D type.
#pragma once
#include <cstdint>

namespace xso {
extern bool g_armed;                 // XL_OVERLAY was set (read at first use)
void configure();                    // reads the environment once
// Per present, first thing: the frame's timestamp (QPC ticks) into the ring; the key.
void frame_begin(uint64_t qpc_ticks, void* window);
bool visible();
bool due();                          // the statistics are to be gathered at this frame (twice a second)
// Swap chain made / gone (device and queue are the host's; `buffers`: the chain's three back buffers, `format` a
// host DXGI_FORMAT that is a plain (non-sRGB) render target format, `adapter` an IDXGIAdapter3).
bool create(void* device, void* queue, void* adapter, void* const* buffers, unsigned count, unsigned format,
            unsigned width, unsigned height);
void destroy();
// What only the layer knows, handed in before record().
struct Extra {
    uint64_t live_bytes, cache_bytes;
    double gpu_ms;                   // GPU busy time per frame (XL_D3D_GPU_TIMING); < 0: none
};
// Draws the box into `back` (which is in COPY_DEST and stays there) on `list`; `slot`: the present ring's entry
// (its previous use has completed). False: nothing drawn.
bool record(void* list, void* back, unsigned back_index, unsigned slot, const Extra& extra);
void log();                          // own cost, into the log
// A fifth line under the statistics (null: none), from the next record() on (XL_DEBUG_VIEW's notice; xs_gview.h).
void banner(const char* text);
}  // namespace xso
