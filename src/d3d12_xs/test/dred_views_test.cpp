// WARP creates the buffer. There is no command queue and no GPU work to complete.
#include "../xs_float_views.h"
#include "../xs_dred_views.h"
#include "../xs_cbv_words.h"
#include "../xs_format_support.h"
#include <cstdio>
using namespace xs;
int main() {
    // A copied range can start on either side of a 64-descriptor boundary.
    // Keep the snapshot while the source changes and check both adjacent canaries.
    DescriptorHeap proof{};
    std::atomic<uint64_t> bits[3 * ViewPlaneCount]{};
    proof.float_views = bits;
    proof.count = 131;
    write_float_bits(&proof, 62, 6, 0x2b);
    write_float_bits(&proof, 123, 6, float_view_mask(&proof, 62));
    write_float_bits(&proof, 64, 2);
    if (float_view_mask(&proof, 61) % 128 != 0x46 || float_view_mask(&proof, 122) != 0x56) return 31;
    write_float_bits(&proof, 69, 1, 0, 1);
    if (float_view_mask(&proof, 69, true) != 1 || (float_view_mask(&proof, 69) & 1)) return 34;
    write_float_bits(&proof, 69, 1);
    if (float_view_mask(&proof, 69, true)) return 35;
    write_float_bits(&proof, 129, 64, ~0ull);
    if (float_view_mask(&proof, 129) != 3 || float_view_mask(&proof, 131)) return 32;
    write_float_bits(&proof, 62, 69);
    if (float_view_mask(&proof, 62) || float_view_mask(&proof, 126)) return 33;
    if (known_float_channels(host::DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) != 1 ||
        known_float_channels(host::DXGI_FORMAT_R24_UNORM_X8_TYPELESS) != 1 ||
        known_float_channels(host::DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) != 0 ||
        known_float_channels(host::DXGI_FORMAT_X24_TYPELESS_G8_UINT) != 0 ||
        known_float_channels(host::DXGI_FORMAT_R32_SINT) >= 0 ||
        known_float_channels(host::DXGI_FORMAT_R32G8X24_TYPELESS) >= 0) return 36;
    write_float_bits(&proof, 63, 5, 0, 0, 0x6, 0x9);
    const uint64_t floats = float_view_mask(&proof, 63, TypedFloat);
    const uint64_t uints = float_view_mask(&proof, 63, TypedUint);
    if (floats != 0x9 || uints != 0x6 ||
        view_class_mismatches(floats, uints, 1, 2, 0xc) ||
        view_class_mismatches(floats, uints, 2, 1, 0x1c) != 0x13 ||
        view_class_mismatches(floats | 2, uints, 0, 0, 2) != 2) return 37;
    write_float_bits(&proof, 63, 5, 0, 0, 1, 0xe);
    if (view_class_mismatches(float_view_mask(&proof, 63, TypedFloat),
                              float_view_mask(&proof, 63, TypedUint), floats, uints) != 0x7) return 38;
    puts("typed view classes: depth and stencil planes, crossed bitmap boundary, wrong arms and rewrite controls passed");
    uint32_t words[8]{}, elsewhere[8]{};
    CbvWords original{D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_STRIDE + 0x12340,
                      D3D12XBOX_DESCRIPTOR_CONSTANT_BUFFER_VIEW_NATIVE_FORMAT + 8};
    // A title can place a live link at byte 24 of the same heap stride.
    const uint64_t link = 0x56789000;
    memcpy(words + 6, &link, sizeof(link));
    const uint32_t gen = uint32_t(original.size) ^ 0x1cu;
    CbvCacheSlot cache{};
    store_cbv(words, original);
    if (!native_cbv(words) || memcmp(words + 6, &link, 8) || cbv_current(cache, original, 11, gen)) return 11;
    cache = {original, 11, gen};
    if (!cbv_current(cache, cbv_value(words), 11, gen)) return 12;
    memcpy(elsewhere, words, sizeof(words));
    store_cbv(words, {original.address + 16, original.size});
    if (cbv_current(cache, cbv_value(elsewhere), 12, gen) || cbv_current(cache, cbv_value(words), 11, gen) ||
        cbv_current(cache, original, 11, gen + 1) || memcmp(words + 6, &link, 8)) return 13;
    // Former stamp, in the harness allocation only. This reconstructs the exact cursor measured at the fault.
    const uint64_t legacy = original.size ^ (0x5843425600000000ull | gen);
    memcpy(elsewhere + 6, &legacy, sizeof(legacy));
    if (legacy != 0x5841026a0000001cull || !memcmp(elsewhere + 6, &link, 8)) return 14;
    printf("CBV private cache and 16-byte store preserve the link; old stamp produces %016llx\n", legacy);
    host::IDXGIFactory4* factory = nullptr;
    if (FAILED(host::CreateDXGIFactory2(0, __uuidof(host::IDXGIFactory4), (void**)&factory)))
        return 1;
    host::IDXGIAdapter* warp = nullptr;
    HRESULT hr = factory->EnumWarpAdapter(__uuidof(host::IDXGIAdapter), (void**)&warp);
    factory->Release();
    if (FAILED(hr))
        return 2;
    auto dll = LoadLibraryW(L"d3d12.dll");
    using Create = HRESULT(WINAPI*)(IUnknown*, host::D3D_FEATURE_LEVEL, REFIID, void**);
    auto create = dll ? (Create)GetProcAddress(dll, "D3D12CreateDevice") : nullptr;
    host::ID3D12Device* dev = nullptr;
    hr = create ? create(warp, host::D3D_FEATURE_LEVEL_11_0, __uuidof(host::ID3D12Device), (void**)&dev) : E_FAIL;
    warp->Release();
    if (FAILED(hr))
        return 3;
    host::D3D12_FEATURE_DATA_FORMAT_SUPPORT support{host::DXGI_FORMAT_R32_UINT};
    if (FAILED(dev->CheckFeatureSupport(host::D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(view_support(support) & (1 << V_UAV)))
        return 15;
    // Both controls matter: the old predicate rejects a valid storage-only format and
    // accepts video encode plus typed store even without the typed-view capability.
    support.Support1 = host::D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    support.Support2 = host::D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    if (!(view_support(support) & (1 << V_UAV)) || ((unsigned)support.Support1 & 0x40000000))
        return 16;
    support.Support1 = host::D3D12_FORMAT_SUPPORT1_VIDEO_ENCODER;
    if ((view_support(support) & (1 << V_UAV)) || !((unsigned)support.Support1 & 0x40000000))
        return 17;
    support.Support1 = host::D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    support.Support2 = host::D3D12_FORMAT_SUPPORT2_NONE;
    if (view_support(support) & (1 << V_UAV))
        return 18;
    puts("Typed UAV: WARP R32_UINT supported, storage-only and video-only controls distinguished");
    host::ID3D12Resource* res = nullptr;
    host::D3D12_RESOURCE_DESC r{};
    r.Dimension = host::D3D12_RESOURCE_DIMENSION_BUFFER;
    r.Width = 256;
    r.Height = r.DepthOrArraySize = r.MipLevels = r.SampleDesc.Count = 1;
    r.Layout = host::D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    host::D3D12_HEAP_PROPERTIES h{};
    h.Type = host::D3D12_HEAP_TYPE_DEFAULT;
    hr = dev->CreateCommittedResource(&h, host::D3D12_HEAP_FLAG_NONE, &r, host::D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(host::ID3D12Resource), (void**)&res);
    if (FAILED(hr))
        return 4;
    host::D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = host::D3D12_SRV_DIMENSION_BUFFER;
    v.Format = host::DXGI_FORMAT_R32_TYPELESS;
    v.Buffer.Flags = host::D3D12_BUFFER_SRV_FLAG_RAW;
    v.Buffer.FirstElement = 4;
    v.Buffer.NumElements = 60;
    dred::register_range(0x1000, 1, 32);
    dred::register_range(0x2000, 1, 32);
    dred::write({0x1000}, res, &v, 0x3000);
    dred::copy(1, {0x2000}, {0x1000}, 32);
    auto bound = dred::read(0x2000);
    if (bound.title_bytes_at != 0x3000 || !bound.life || !bound.version || bound.elements != 60 || bound.first != 4 || dred::destroyed_at(bound) != 0)
        return 5;
    host::D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    memset(&uav, 0xcd, sizeof(uav));
    uav.Format = host::DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = host::D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D = {3, 0};
    dred::write({0x1000}, nullptr, &uav);
    auto texture = dred::read(0x1000);
    if (texture.words[0] != 3 || texture.words[1] != 0) return 19;
    for (unsigned i = 2; i < 8; ++i)
        if (texture.words[i]) return 20;
    uav.ViewDimension = host::D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = uav.Buffer.CounterOffsetInBytes = 0;
    uav.Buffer.NumElements = uav.Buffer.StructureByteStride = 4;
    uav.Buffer.Flags = host::D3D12_BUFFER_UAV_FLAG_NONE;
    dred::write({0x1000}, res, &uav, res);
    auto counter = dred::read(0x1000);
    if (counter.words[7] || counter.counter_life != bound.life || counter.counter != bound.object) return 21;
    auto before = dred::stamp();
    res->Release();
    auto end = dred::destroyed_at(bound);
    if (end == UINT64_MAX || end <= before || dred::destroyed_at(counter.counter_life) != end)
        return 6;
    // Control: the descriptor still has exactly the same resource address and revision.
    // The lifetime callback detects that using this unmodified descriptor would be invalid.
    auto stale = dred::read(0x2000);
    if (stale.object != bound.object || stale.version != bound.version || dred::destroyed_at(stale) != end)
        return 7;
    dred::write({0x1000}, nullptr, &v);
    if (dred::read(0x1000).life || dred::read(0x2000).life != bound.life)
        return 8;
    DescriptorHeap heap{};
    heap.host_cpu = 0x2000;
    heap.host_count = 1;
    heap.host_increment = 32;
    dred::forget(&heap);
    if (dred::read(0x2000).kind != 0 || dred::read(0x1000).kind != 1)
        return 9;
    dev->Release();
    FreeLibrary(dll);
    puts("DRED views: descriptor copy and overwrite, destruction despite unchanged pointer, heap retirement passed");
}
