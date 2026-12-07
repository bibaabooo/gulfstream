// acphal.dll: the XMA decoder block (one SHAPE_XMA_CONTEXT per voice), run by the engine thread each audio frame.
#pragma once
#include <cstdint>

struct SHAPE_XMA_CONTEXT;

namespace acp {

// What the decoder keeps between frames for one context, beside the context itself.
struct XmaState {
    uint32_t frames;          // frames walked since enabled
    uint32_t stalled;         // frames run without input or output space
    uint32_t logged;
};

void xma_start(XmaState& s, SHAPE_XMA_CONTEXT& c);                       // ENABLE_XMA_CONTEXT
void xma_run_frame(XmaState& s, SHAPE_XMA_CONTEXT& c);                   // once per audio frame while enabled
void xma_consumed(XmaState& s, SHAPE_XMA_CONTEXT& c, uint32_t blocks);   // INCREMENT_XMA_WRITE_BUFFER_OFFSET_READ

}  // namespace acp
