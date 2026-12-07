// xapu.dll: one Opus decoder = Windows' own Opus decoder (MSOpusDecoder.dll, a Media Foundation transform found by
// its input type MFAudioFormat_Opus). Raw Opus packets (RFC 6716, no container) in, 48 kHz float out, interleaved.
// Everything is made once per decoder (the transform, one input and one output sample with their buffers) and
// reused for every packet: a packet costs ProcessInput + ProcessOutput and two copies, nothing is allocated.
#pragma once
#include <windows.h>
#include <cstdint>

struct IMFTransform;
struct IMFSample;
struct IMFMediaBuffer;

namespace xapu {

// The output sample a decoder writes into: one per worker thread (the decoder asks for 512 KiB; a decoder per
// stream would hold that per stream, so the decoders of one connection share the worker's).
class OpusOutput {
public:
    bool open(uint32_t bytes);
    void close();
    IMFSample* sample = nullptr;
    IMFMediaBuffer* buffer = nullptr;
};

class OpusDecoder {
public:
    static constexpr uint32_t kMaxPacketBytes = 8192;       // one packet; RFC 6716 allows 1275 per frame, 120 ms
    static constexpr uint32_t kMaxFrames = 5760;            // 120 ms at 48 kHz

    // Process-wide: Media Foundation started (refcounted by MFStartup itself).
    static bool startup();
    static void shutdown();

    bool open(uint32_t channels);   // 1 or 2
    void close();
    bool reset();                   // drop the decoder's state (a new stream on the same decoder)
    // Decodes one packet into `out` (channels x frames floats, interleaved). Returns the frames written, -1 on error.
    // `output` is used when the transform does not provide its own samples; its size must be output_bytes().
    int decode(const uint8_t* packet, uint32_t bytes, float* out, uint32_t max_frames, OpusOutput& output);
    uint32_t output_bytes() const { return output_bytes_; }
    uint32_t channels() const { return channels_; }
    bool is_open() const { return mft_ != nullptr; }

private:
    IMFTransform* mft_ = nullptr;
    IMFSample* in_ = nullptr;
    IMFMediaBuffer* in_buffer_ = nullptr;
    uint32_t output_bytes_ = 0;
    bool provides_samples_ = false;
    uint32_t channels_ = 0;
    int64_t time_ = 0;
};

// Live decoders and transforms (for the counters: back to zero at the end).
extern volatile long g_decoders_live;

}  // namespace xapu
