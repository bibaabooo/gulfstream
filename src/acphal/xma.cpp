// acphal.dll: the XMA decoder block. FIRST VERSION: contexts are tracked and their output ring is kept consistent
// with the title's reads, but no XMA frame is decoded yet (TODO, counted: xma_errors / the log say so).
#define WIN32_LEAN_AND_MEAN
#include "xl.h"
#include "acphal_internal.h"
#include "xma.h"

#include <acphal.h>

namespace acp {

void xma_start(XmaState& s, SHAPE_XMA_CONTEXT& c) {
    s = XmaState{};
    static long told;
    if (_InterlockedIncrement(&told) <= 8) {
        xl::log("acphal: XMA context %u enabled: %s, rate %u, read0 %#x (%u x 2 KiB), read1 %#x (%u), valid %u, cur %u, "
                "offsetRead %u bits, write %#x (%u x 256 B), loops %u",
                uint32_t(&c - g_ctx.xma), c.numChannels ? "stereo" : "mono", c.sampleRate, c.ptrRead0, c.sizeRead0,
                c.ptrRead1, c.sizeRead1, c.validBuffer, c.currentBuffer, c.offsetRead, c.ptrWrite, c.sizeWrite,
                c.numLoops);
    }
}

void xma_run_frame(XmaState& s, SHAPE_XMA_CONTEXT&) {
    if (!s.logged++) {
        static long told;
        if (!_InterlockedExchange(&told, 1)) xl::log("TODO acphal: XMA decoding not written: enabled contexts give no output");
    }
    s.stalled++;
}

void xma_consumed(XmaState&, SHAPE_XMA_CONTEXT& c, uint32_t blocks) {
    uint32_t size = c.sizeWrite ? c.sizeWrite : 32;
    c.writeBufferOffsetRead = (c.writeBufferOffsetRead + blocks) % size;
    if (blocks) c.validWrite = 1;
}

}  // namespace acp
