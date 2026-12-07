// Test of xlrt's sound switch without the title: run\sound_test.exe (built and run by build.cmd), exit 0 = passed.
// It plays one second of a quiet tone through the host's WASAPI exactly as the title does (enumerator from its own
// CoCreateInstance import, which XlrtStart replaces, shared-mode event-driven client, render client) and checks:
//   1. the recording (GULFSTREAM_SOUND_CAPTURE in a temporary folder) holds exactly the bytes submitted, one CSV row per
//      buffer;
//   2. the output is muted: the peak meter of this process's audio session stays at 0 while the tone is submitted;
//   3. the same for a spatial stream (ISpatialAudioClient, two static objects), which is what the title renders with.
// `sound_test --control` is the positive control (played at session volume 0: the meter must see the tones).
// Without an audio device the test says so and passes (nothing to check).
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <spatialaudioclient.h>
#include <endpointvolume.h>
#include <cmath>
#include <cstdio>
#include <share.h>
#include <string>
#include <vector>
#include "xlrt.h"

static int g_failed = 0;
static void check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failed++;
}

// The data chunk of a WAV file (empty when there is none).
static std::vector<BYTE> wav_data(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    std::vector<BYTE> wav;
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER n{};
        GetFileSizeEx(f, &n);
        wav.resize(size_t(n.QuadPart));
        DWORD got = 0;
        ReadFile(f, wav.data(), DWORD(wav.size()), &got, nullptr);
        CloseHandle(f);
    }
    if (wav.size() < 12 || memcmp(wav.data(), "RIFF", 4) || memcmp(wav.data() + 8, "WAVE", 4)) return {};
    for (size_t at = 12; at + 8 <= wav.size();) {
        DWORD chunk = *reinterpret_cast<DWORD*>(&wav[at + 4]);
        if (!memcmp(&wav[at], "data", 4)) {
            if (at + 8 + chunk > wav.size()) return {};
            return std::vector<BYTE>(wav.begin() + at + 8, wav.begin() + at + 8 + chunk);
        }
        at += 8 + chunk + (chunk & 1);
    }
    return {};
}

static int count_rows(const std::wstring& path) {
    FILE* csv = _wfsopen(path.c_str(), L"r", _SH_DENYNO);
    int rows = -1;  // the header line
    char line[512];
    while (csv && fgets(line, sizeof line, csv)) rows++;
    if (csv) fclose(csv);
    return rows;
}

int wmain(int argc, wchar_t** argv) {
    // --control: the positive control of check 2, run by hand: output PLAYED (GULFSTREAM_SOUND=1) with the session's
    // volume at 0 (inaudible). A peak above 0 then shows that the meter sees this stream before the session volume,
    // so that 0 in the muted run means "muted" and not "the meter sees nothing".
    bool control = argc > 1 && !wcscmp(argv[1], L"--control");
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring root = std::wstring(temp) + L"xlrt_sound_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(root.c_str(), nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_GAME", root.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_DATA", root.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", (root + L"\\test.log").c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_SOUND", control ? L"1" : nullptr);  // the default: muted
    std::wstring base = root + L"\\cap";
    SetEnvironmentVariableW(L"GULFSTREAM_SOUND_CAPTURE", base.c_str());
    XlrtStart();  // replaces this program's CoCreateInstance import as it does the title's

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
        printf("no audio render device: nothing to test\n");
        return 0;
    }
    IAudioClient* client = nullptr;
    check(SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))), "audio client");
    WAVEFORMATEX* mix = nullptr;
    client->GetMixFormat(&mix);
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    check(SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0, mix, nullptr)), "shared event-driven stream");
    client->SetEventHandle(ready);
    UINT32 size = 0;
    client->GetBufferSize(&size);
    IAudioRenderClient* render = nullptr;
    check(SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render))), "render client");
    // The session's peak meter: what this process's stream contributes to the mix.
    IAudioSessionControl* session = nullptr;
    IAudioMeterInformation* meter = nullptr;
    if (SUCCEEDED(client->GetService(__uuidof(IAudioSessionControl), reinterpret_cast<void**>(&session))) && session) {
        session->QueryInterface(__uuidof(IAudioMeterInformation), reinterpret_cast<void**>(&meter));
    }
    if (control) {
        ISimpleAudioVolume* volume = nullptr;
        bool quiet = SUCCEEDED(client->GetService(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&volume))) && volume &&
                     SUCCEEDED(volume->SetMasterVolume(0.0f, nullptr));
        if (volume) volume->Release();
        if (!quiet) {
            printf("control: the session volume cannot be set to 0: not played\n");
            return 1;
        }
    }
    bool is_float = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                    (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                     reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT);
    std::vector<BYTE> submitted;
    UINT32 block = mix->nBlockAlign, channels = mix->nChannels, rate = mix->nSamplesPerSec;
    unsigned long long written = 0;
    int buffers = 0;
    float peak = 0;
    client->Start();
    ULONGLONG until = GetTickCount64() + 1000;
    while (GetTickCount64() < until) {
        WaitForSingleObject(ready, 100);
        UINT32 padding = 0;
        client->GetCurrentPadding(&padding);
        UINT32 frames = size - padding;
        BYTE* data = nullptr;
        if (!frames || FAILED(render->GetBuffer(frames, &data))) continue;
        for (UINT32 f = 0; f < frames; f++) {
            double v = 0.05 * sin(2 * 3.14159265358979 * 440.0 * double(written + f) / rate);
            for (UINT32 c = 0; c < channels; c++) {
                BYTE* at = data + f * block + c * (block / channels);
                if (is_float) *reinterpret_cast<float*>(at) = float(v);
                else if (block / channels == 2) *reinterpret_cast<short*>(at) = short(v * 32767);
                else memset(at, 0, block / channels);
            }
        }
        submitted.insert(submitted.end(), data, data + frames * block);
        written += frames;
        render->ReleaseBuffer(frames, 0);
        buffers++;
        float p = 0;
        if (meter && SUCCEEDED(meter->GetPeakValue(&p)) && p > peak) peak = p;
    }
    client->Stop();
    XlrtSoundFlush();
    printf("%d buffers, %llu frames, format %u ch %u Hz block %u %s; session peak %.4f\n", buffers, written, channels, rate, block,
           is_float ? "float" : "int", peak);

    // 1. the recording
    std::vector<BYTE> got = wav_data(base + L".s0.wav");
    check(!got.empty(), "the recording is a WAV file");
    check(got == submitted, "the recording holds exactly the submitted bytes");
    check(count_rows(base + L".s0.csv") == buffers, "one row per buffer");
    // 2. muted
    if (meter && control) check(peak > 0.0f, "control: played at session volume 0, the session's peak meter sees the tone");
    else if (meter) check(peak == 0.0f, "muted: the session's peak meter stays at 0");
    else printf("skip  no session peak meter on this host\n");

    // 3. the same through a spatial stream (what the title uses): two static objects, a tone on each.
    ISpatialAudioClient* spatial = nullptr;
    if (SUCCEEDED(device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&spatial))) && spatial) {
        IAudioFormatEnumerator* formats = nullptr;
        WAVEFORMATEX* of = nullptr;
        spatial->GetSupportedAudioObjectFormatEnumerator(&formats);
        if (formats) formats->GetFormat(0, &of);
        HANDLE pass = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SpatialAudioObjectRenderStreamActivationParams ap{of, AudioObjectType(AudioObjectType_FrontLeft | AudioObjectType_FrontRight), 0, 0,
                                                          AudioCategory_GameEffects, pass, nullptr};
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof ap;
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
        ISpatialAudioObjectRenderStream* st = nullptr;
        ISpatialAudioObject *left = nullptr, *right = nullptr;
        HRESULT hr = of ? spatial->ActivateSpatialAudioStream(&pv, __uuidof(ISpatialAudioObjectRenderStream), reinterpret_cast<void**>(&st)) : E_FAIL;
        check(SUCCEEDED(hr) && st, "spatial stream");
        if (st) {
            st->ActivateSpatialAudioObject(AudioObjectType_FrontLeft, &left);
            st->ActivateSpatialAudioObject(AudioObjectType_FrontRight, &right);
            std::vector<float> sent;
            int passes = 0;
            float speak = 0;
            unsigned long long n = 0;
            st->Start();
            ULONGLONG end = GetTickCount64() + 1000;
            while (left && right && GetTickCount64() < end) {
                WaitForSingleObject(pass, 100);
                UINT32 available = 0, frames = 0;
                if (FAILED(st->BeginUpdatingAudioObjects(&available, &frames))) continue;
                BYTE *bl = nullptr, *br = nullptr;
                UINT32 ll = 0, lr = 0;
                left->GetBuffer(&bl, &ll);
                right->GetBuffer(&br, &lr);
                float* fl = reinterpret_cast<float*>(bl);
                float* fr = reinterpret_cast<float*>(br);
                for (UINT32 f = 0; f < frames; f++) {
                    fl[f] = float(0.05 * sin(2 * 3.14159265358979 * 440.0 * double(n + f) / of->nSamplesPerSec));
                    fr[f] = float(0.05 * sin(2 * 3.14159265358979 * 660.0 * double(n + f) / of->nSamplesPerSec));
                    sent.push_back(fl[f]);
                    sent.push_back(fr[f]);
                }
                n += frames;
                st->EndUpdatingAudioObjects();
                passes++;
                float p = 0;
                if (meter && SUCCEEDED(meter->GetPeakValue(&p)) && p > speak) speak = p;
            }
            st->Stop();
            XlrtSoundFlush();
            printf("spatial: %d passes, %llu frames, objects %u Hz %u bits; session peak %.4f\n", passes, n, of->nSamplesPerSec,
                   of->wBitsPerSample, speak);
            std::vector<BYTE> rec = wav_data(base + L".s1.wav");
            check(rec.size() == sent.size() * 4 && !memcmp(rec.data(), sent.data(), rec.size()),
                  "spatial: the recording holds exactly the two objects' samples, interleaved");
            check(count_rows(base + L".s1.csv") == passes, "spatial: one row per pass");
            if (meter && control) check(speak > 0.0f, "spatial control: played at session volume 0, the meter sees the tones");
            else if (meter) check(speak == 0.0f, "spatial: muted, the session's peak meter stays at 0");
            if (left) left->Release();
            if (right) right->Release();
            st->Release();
        }
        if (of) CoTaskMemFree(of);
        if (formats) formats->Release();
        spatial->Release();
    } else {
        printf("skip  no spatial audio client on this host\n");
    }

    if (control) {
        ISimpleAudioVolume* volume = nullptr;
        if (SUCCEEDED(client->GetService(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&volume))) && volume) {
            volume->SetMasterVolume(1.0f, nullptr);  // Windows remembers it per program: back to the default
            volume->Release();
        }
    }
    if (meter) meter->Release();
    if (session) session->Release();
    render->Release();
    client->Release();
    CoTaskMemFree(mix);
    device->Release();
    enumerator->Release();
    printf("sound_test: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
