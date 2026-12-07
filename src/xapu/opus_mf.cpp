// xapu.dll: Windows' Opus decoder as a reusable packet decoder (see opus_mf.h).
#define WIN32_LEAN_AND_MEAN
#include "opus_mf.h"
#include "xl.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <cstring>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

namespace xapu {

volatile long g_decoders_live;

namespace {
// MFAudioFormat_Opus: the FOURCC-style subtype 0x704F ("Op") on the audio base GUID.
const GUID kOpus = {0x0000704F, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
template <class T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}
}  // namespace

bool OpusDecoder::startup() { return SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)); }
void OpusDecoder::shutdown() { MFShutdown(); }

bool OpusDecoder::open(uint32_t channels) {
    close();
    channels_ = channels;
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Audio, kOpus};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                           &in, nullptr, &acts, &n);
    if (SUCCEEDED(hr) && n) hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft_));
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    if (FAILED(hr) || !n || !mft_) {
        static long told;
        if (!_InterlockedExchange(&told, 1)) xl::log("xapu: no Opus decoder in Media Foundation (%#x, %u found)", (unsigned)hr, n);
        mft_ = nullptr;
        return false;
    }
    // Input: Opus, 48 kHz, the channel count; the identification header (RFC 7845 "OpusHead") as user data with
    // pre-skip 0: the title says itself which decoded frames to drop (firstFrameIndex).
    IMFMediaType* t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, kOpus);
    t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
    t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    uint8_t head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, uint8_t(channels), 0, 0, 0x80, 0xBB, 0, 0, 0, 0, 0};
    t->SetBlob(MF_MT_USER_DATA, head, sizeof head);
    hr = mft_->SetInputType(0, t, 0);
    t->Release();
    if (FAILED(hr)) {
        xl::log("xapu: Opus decoder refuses the input type (%#x)", (unsigned)hr);
        close();
        return false;
    }
    // Output: the first float type it offers with our channel count.
    bool set = false;
    for (DWORD i = 0; !set; i++) {
        IMFMediaType* o = nullptr;
        if (FAILED(mft_->GetOutputAvailableType(0, i, &o))) break;
        GUID sub{};
        UINT32 ch = 0;
        o->GetGUID(MF_MT_SUBTYPE, &sub);
        o->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        if (sub == MFAudioFormat_Float && ch == channels) set = SUCCEEDED(mft_->SetOutputType(0, o, 0));
        o->Release();
    }
    if (!set) {
        xl::log("xapu: Opus decoder offers no float output with %u channels", channels);
        close();
        return false;
    }
    MFT_OUTPUT_STREAM_INFO info{};
    mft_->GetOutputStreamInfo(0, &info);
    {
        static long told;
        if (!_InterlockedExchange(&told, 1))
            xl::log("xapu: Opus decoder output stream: flags %#x, size %u, alignment %u", info.dwFlags, info.cbSize, info.cbAlignment);
    }
    provides_samples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    MFCreateSample(&in_);
    MFCreateMemoryBuffer(kMaxPacketBytes, &in_buffer_);
    in_->AddBuffer(in_buffer_);
    output_bytes_ = kMaxFrames * channels * sizeof(float);
    if (info.cbSize > output_bytes_) output_bytes_ = info.cbSize;
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    time_ = 0;
    _InterlockedIncrement(&g_decoders_live);
    return true;
}

void OpusDecoder::close() {
    if (mft_) _InterlockedDecrement(&g_decoders_live);
    release(in_buffer_);
    release(in_);
    release(mft_);
}

bool OpusDecoder::reset() {
    if (!mft_) return false;
    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    time_ = 0;
    return true;
}

bool OpusOutput::open(uint32_t bytes) {
    close();
    if (FAILED(MFCreateSample(&sample)) || FAILED(MFCreateMemoryBuffer(bytes, &buffer))) return false;
    sample->AddBuffer(buffer);
    return true;
}
void OpusOutput::close() {
    release(buffer);
    release(sample);
}

int OpusDecoder::decode(const uint8_t* packet, uint32_t bytes, float* out, uint32_t max_frames, OpusOutput& output) {
    if (!mft_ || !bytes || bytes > kMaxPacketBytes) return -1;
    BYTE* p = nullptr;
    in_buffer_->Lock(&p, nullptr, nullptr);
    memcpy(p, packet, bytes);
    in_buffer_->Unlock();
    in_buffer_->SetCurrentLength(bytes);
    in_->SetSampleTime(time_);
    in_->SetSampleDuration(200000);
    HRESULT hr = mft_->ProcessInput(0, in_, 0);
    if (FAILED(hr)) {
        static long told;
        if (_InterlockedIncrement(&told) <= 3) xl::log("xapu: Opus ProcessInput(%u bytes) -> %#x", bytes, (unsigned)hr);
        return -1;
    }
    uint32_t frames = 0;
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.pSample = provides_samples_ ? nullptr : output.sample;
        if (!provides_samples_) output.buffer->SetCurrentLength(0);
        DWORD status = 0;
        hr = mft_->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (FAILED(hr)) {
            static long told;
            if (_InterlockedIncrement(&told) <= 3) xl::log("xapu: Opus ProcessOutput -> %#x (status %#x)", (unsigned)hr, status);
            return frames ? int(frames) : -1;
        }
        IMFMediaBuffer* b = nullptr;
        ob.pSample->ConvertToContiguousBuffer(&b);
        BYTE* q = nullptr;
        DWORD len = 0;
        b->Lock(&q, nullptr, &len);
        uint32_t got = len / (channels_ * sizeof(float));
        uint32_t take = got < max_frames - frames ? got : max_frames - frames;
        memcpy(out + size_t(frames) * channels_, q, size_t(take) * channels_ * sizeof(float));
        b->Unlock();
        b->Release();
        if (provides_samples_) ob.pSample->Release();
        frames += take;
        if (frames == max_frames) break;
    }
    time_ += int64_t(frames) * 10000000 / 48000;
    return int(frames);
}

}  // namespace xapu
