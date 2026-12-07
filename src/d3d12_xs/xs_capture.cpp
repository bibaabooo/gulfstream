// d3d12_xs: pictures of what is presented (see xs_capture.h). One translation unit with the HOST's headers at
// global scope (and WIC's), so that the rest of the module keeps the console's.
#include <windows.h>

#include <d3d12.h>
#include <wincodec.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <vector>

#include "xl.h"
#include "xs_capture.h"

namespace xsc {

namespace {

struct State {
    bool checked = false, on = false;
    wchar_t folder[MAX_PATH] = L"";
    ULONGLONG interval_ms = 10000, next_at = 0, started_at = 0;
    std::atomic<bool> busy{false};
    ID3D12CommandQueue* queue = nullptr;   // ours, a copy queue
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    ID3D12Resource* readback = nullptr;
    uint64_t readback_bytes = 0;
    HANDLE wake = nullptr;
    // what the thread encodes
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t frame = 0, seconds = 0;
    std::atomic<uint64_t> taken{0}, skipped{0};
};
State g;

void check() {
    g.checked = true;
    wchar_t value[MAX_PATH];
    if (!GetEnvironmentVariableW(L"XL_CAPTURE", value, MAX_PATH) || value[0] == L'0') {
        return;
    }
    lstrcpyW(g.folder, (value[0] == L'1' && !value[1]) ? L"C:\\gulfstream-work\\xl-scratch\\pipe\\frames" : value);
    CreateDirectoryW(g.folder, nullptr);
    if (GetEnvironmentVariableW(L"XL_CAPTURE_SECONDS", value, 16)) {
        g.interval_ms = (ULONGLONG)(_wtof(value) * 1000);
    }
    g.on = true;
    g.started_at = GetTickCount64();
    g.next_at = g.started_at + g.interval_ms;
}

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
    float v = exponent == 0 ? mantissa / 1024.0f * 6.1035156e-5f
                            : exponent == 31 ? 65504.0f : std::ldexp(1.0f + mantissa / 1024.0f, (int)exponent - 15);
    return sign ? -v : v;
}

// One texel as 8-bit B, G, R.
void texel(const uint8_t* p, DXGI_FORMAT format, uint8_t out[3]) {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        out[0] = p[0], out[1] = p[1], out[2] = p[2];
        return;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
        const uint32_t v = *(const uint32_t*)p;
        out[2] = (uint8_t)((v & 1023) >> 2), out[1] = (uint8_t)(((v >> 10) & 1023) >> 2), out[0] = (uint8_t)(((v >> 20) & 1023) >> 2);
        return;
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        const uint16_t* h = (const uint16_t*)p;
        for (int c = 0; c < 3; c++) {
            float f = half_to_float(h[c]);
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            out[2 - c] = (uint8_t)(f * 255.0f + 0.5f);
        }
        return;
    }
    default:   // R8G8B8A8 and the rest of the 32-bit ones
        out[0] = p[2], out[1] = p[1], out[2] = p[0];
        return;
    }
}

bool write_png(const wchar_t* path, UINT width, UINT height, const uint8_t* bgr, size_t bytes) {
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
              SUCCEEDED(factory->CreateStream(&stream)) &&
              SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
              SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
              SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
              SUCCEEDED(frame->SetSize(width, height));
    WICPixelFormatGUID pixel = GUID_WICPixelFormat24bppBGR;
    ok = ok && SUCCEEDED(frame->SetPixelFormat(&pixel)) && pixel == GUID_WICPixelFormat24bppBGR &&
         SUCCEEDED(frame->WritePixels(height, width * 3, (UINT)bytes, (BYTE*)bgr)) &&
         SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    return ok;
}

DWORD WINAPI capture_thread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"xl frame capture");
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        WaitForSingleObject(g.wake, INFINITE);
        if (g.fence->GetCompletedValue() < g.value) {
            g.fence->SetEventOnCompletion(g.value, done);
            if (WaitForSingleObject(done, 5000) != WAIT_OBJECT_0) {
                xl::log("d3d12_xs capture: the copy did not complete in 5 s; no more pictures");
                return 0;   // `busy` stays set: nothing more is taken
            }
        }
        const UINT width = g.footprint.Footprint.Width, height = g.footprint.Footprint.Height;
        const UINT out_w = width / 2, out_h = height / 2, row_pitch = g.footprint.Footprint.RowPitch;
        const UINT bytes_per_texel = g.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        uint8_t* mapped = nullptr;
        D3D12_RANGE range{0, (SIZE_T)g.readback_bytes};
        if (FAILED(g.readback->Map(0, &range, (void**)&mapped))) {
            g.busy = false;
            continue;
        }
        std::vector<uint8_t> bgr((size_t)out_w * out_h * 3);
        uint64_t sum[3] = {0, 0, 0}, lit = 0;
        UINT min_x = out_w, min_y = out_h, max_x = 0, max_y = 0;
        for (UINT y = 0; y < out_h; y++) {
            for (UINT x = 0; x < out_w; x++) {
                unsigned acc[3] = {0, 0, 0};
                for (UINT dy = 0; dy < 2; dy++) {
                    const uint8_t* row = mapped + g.footprint.Offset + (size_t)(2 * y + dy) * row_pitch;
                    for (UINT dx = 0; dx < 2; dx++) {
                        uint8_t t[3];
                        texel(row + (size_t)(2 * x + dx) * bytes_per_texel, g.format, t);
                        acc[0] += t[0], acc[1] += t[1], acc[2] += t[2];
                    }
                }
                uint8_t* o = &bgr[((size_t)y * out_w + x) * 3];
                for (int c = 0; c < 3; c++) {
                    o[c] = (uint8_t)(acc[c] / 4);
                    sum[c] += o[c];
                }
                if (o[0] > 8 || o[1] > 8 || o[2] > 8) {
                    lit++;
                    if (x < min_x) min_x = x;
                    if (y < min_y) min_y = y;
                    if (x > max_x) max_x = x;
                    if (y > max_y) max_y = y;
                }
            }
        }
        D3D12_RANGE none{0, 0};
        g.readback->Unmap(0, &none);
        wchar_t path[MAX_PATH + 64];
        swprintf_s(path, L"%s\\frame_%04llus_%06llu.png", g.folder, g.seconds, g.frame);
        const bool ok = write_png(path, out_w, out_h, bgr.data(), bgr.size());
        const double n = (double)out_w * out_h;
        xl::log("d3d12_xs capture: %ls %s (%u x %u of %u x %u, format %d): mean colour R %.1f G %.1f B %.1f, %.2f %% of "
                "pixels not black%s",
                path, ok ? "written" : "NOT written", out_w, out_h, width, height, (int)g.format, sum[2] / n, sum[1] / n,
                sum[0] / n, 100.0 * lit / n, lit ? "" : " (all black)");
        if (lit) {
            xl::log("d3d12_xs capture: what is not black lies in x %u..%u, y %u..%u of the half-size picture", min_x,
                    max_x, min_y, max_y);
        }
        g.taken++;
        g.busy = false;
    }
}

}  // namespace

bool due() {
    if (!g.checked) {
        check();
    }
    return g.on && GetTickCount64() >= g.next_at;
}

// The copy goes into the present's own list, right after the present copy, while the texture is a copy source there
// (2026-11-30: a copy on a queue of ours after the present fence raced the title's next frames, already queued behind
// the present on the title's queue, which clear the same texture: 1 capture in 4 was black, early ones showed a
// later frame's state). No queue, no cross-queue wait: the thread waits for the queue's own fence.
bool record(void* host_device, void* list_, void* texture_, uint64_t frame) {
    auto device = (ID3D12Device*)host_device;
    auto list = (ID3D12GraphicsCommandList*)list_;
    auto texture = (ID3D12Resource*)texture_;
    g.next_at = GetTickCount64() + g.interval_ms;
    if (g.busy.exchange(true)) {
        g.skipped++;   // the last picture is still being written
        return false;
    }
    if (!g.wake) {
        g.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 256 << 10, capture_thread, nullptr, 0, nullptr));
        xl::log("d3d12_xs capture: a picture of the presented frame every %.1f s into %ls (in the present's list, half size PNG)",
                g.interval_ms / 1000.0, g.folder);
    }
    D3D12_RESOURCE_DESC desc = texture->GetDesc();
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &g.footprint, nullptr, nullptr, &total);
    if (total > g.readback_bytes) {
        if (g.readback) g.readback->Release();
        g.readback = nullptr;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = total;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&g.readback)))) {
            g.readback = nullptr;
            g.busy = false;
            return false;
        }
        g.readback_bytes = total;
    }
    g.format = desc.Format;
    g.frame = frame;
    g.seconds = (GetTickCount64() - g.started_at + g.interval_ms) / 1000;
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = g.readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = g.footprint;
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    return true;
}

void submitted(void* fence, uint64_t value) {
    g.fence = (ID3D12Fence*)fence;
    g.value = value;
    SetEvent(g.wake);
}

bool png(const wchar_t* path, unsigned width, unsigned height, const uint8_t* bgr) {
    return write_png(path, width, height, bgr, (size_t)width * height * 3);
}

void log() {
    if (g.on || g.taken) {
        xl::log("d3d12_xs capture: %llu pictures written, %llu skipped (the one before was still being written)",
                g.taken.load(), g.skipped.load());
    }
}

}  // namespace xsc
