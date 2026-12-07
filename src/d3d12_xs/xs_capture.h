// d3d12_xs: pictures of what is presented (XL_CAPTURE), for people and agents who cannot see the screen.
//
// XL_CAPTURE=1 (or a folder; default C:\gulfstream-work\xl-scratch\pipe\frames), XL_CAPTURE_SECONDS (default 10): every
// so many seconds the texture PresentX shows is copied on a COPY queue of ours into a readback buffer, after the present
// copy (a GPU wait on the present fence), and a thread of ours writes it as a PNG (half size, WIC). The title's queue
// waits on the GPU for that one copy before its next work (about a millisecond, once per interval: the texture must
// not be drawn into while it is read). Nothing of it runs on the title's render thread; the present thread records one
// copy list per interval. Title pictures are game data: the folder is outside the tree.
// The interface names no Direct3D type (the module's files see the console's header; this one is in xs_capture.cpp).
#pragma once
#include <cstdint>

namespace xsc {
bool due();   // capture is on and the interval is over: one tick-count compare
// Records the copy of `texture` (a copy source at that point of the list) into `list` (the present's own); false: none.
bool record(void* host_device, void* list, void* texture, uint64_t frame);
// The list was submitted: the copy is done when `fence` (the queue's) reaches `value`.
void submitted(void* fence, uint64_t value);
void log();
// A PNG of 24-bit B, G, R texels, rows packed (also for xs_framedump.cpp).
bool png(const wchar_t* path, unsigned width, unsigned height, const uint8_t* bgr);
}  // namespace xsc
