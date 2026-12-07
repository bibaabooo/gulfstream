// d3d12_xs: XL_DEBUG_VIEW, a diagnostic view that shows one render target of the title's G-buffer pass instead of the
// title's final picture (xs_gview.cpp). NOT a translation change: with the switch unset nothing is wrapped, created or
// recorded (the hot path pays one bool at present).
//
// XL_DEBUG_VIEW=albedo (rt0) | rt1 | rt2: the pass is found live each frame (>= 3 colour targets, rt0 8-bit RGBA/BGRA
// UNORM or SRGB, >= 1280 x 720, most draws in the frame); at the end of that pass (last frame's winner) the chosen
// target is copied into a layer-owned texture on the title's own list, and at present that texture is drawn over the
// back buffer with one full-screen bilinear triangle. F8 toggles between the view and the title's picture.
// The interface names no Direct3D type.
#pragma once

namespace xsg {
extern bool g_on;                    // XL_DEBUG_VIEW was set to a known value (read once, in init)
void init();                         // after the tables are filled (tables_init): reads the switch, wraps entries
// Per present, first thing: the key (only acted on while `window` is the foreground window); last frame's pass
// statistics become this frame's choice.
void frame(void* window);
// Swap chain made / gone (host device, the chain's back buffers, a plain non-sRGB host DXGI_FORMAT).
bool create(void* device, void* const* buffers, unsigned count, unsigned format, unsigned width, unsigned height);
void destroy();
// Draws the copy over `back` (in COPY_DEST, left there) on the present's list; `slot`: the present ring's entry whose
// previous use has completed. False: nothing drawn (view off, or no pass copied this frame: counted).
bool record(void* list, void* back, unsigned back_index, unsigned slot);
const char* banner();                // the overlay's extra line while the view shows; null otherwise
void log();                          // counters since the last call, into the log
}  // namespace xsg
