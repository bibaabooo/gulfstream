// d3d12_xs: how large a texture is in the console's memory. Asked of the console SDK's own layout library, xg_xs.dll
// (its PC build, which the launcher puts beside the title because the title imports it too): nothing is computed
// here. This file sees only that library's header; the rest of the module calls xg_layout with a D3D12 resource
// description, which the library's own description mirrors field by field.
#include <xg_xs.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "xl.h"

namespace xs {

typedef HRESULT(__cdecl* CreateComputer)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);

// The library's answer by description, cached (the title's views name the same few hundred descriptions again and
// again; each answer costs a computer from the library, ~0.6 us): 4,096 entries, open addressing, lock-free reads (an
// entry is published by its hash, written last with release order), inserts under a lock. Refusals are cached as
// well. Full: answered by the library each time (counted).
namespace {
struct LayoutEntry {
    std::atomic<uint64_t> hash;   // 0: empty
    uint8_t desc[56];
    uint64_t size, alignment;
    bool ok;
};
const uint32_t kLayouts = 4096;
LayoutEntry g_layouts[kLayouts];
uint32_t g_layouts_n;
SRWLOCK g_layouts_lock = SRWLOCK_INIT;
std::atomic<uint64_t> g_layout_hits, g_layout_misses, g_layout_full;

uint64_t desc_hash(const uint8_t* d) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 7; i++) {
        uint64_t w;
        memcpy(&w, d + 8 * i, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    return h | 1;
}

bool layout_asked(const void* d3d12_resource_desc, uint64_t* size, uint64_t* alignment) {
    typedef HRESULT(__cdecl* CreateComputer)(const XG_RESOURCE_DESC*, XGTextureAddressComputer**);
    static CreateComputer create = [] {
        HMODULE library = LoadLibraryW(L"xg_xs.dll");
        CreateComputer f = library ? (CreateComputer)GetProcAddress(library, "XGCreateTextureComputer") : nullptr;
        if (!f) {
            xl::log("d3d12_xs: xg_xs.dll (the console SDK's texture layout library) is not beside the title: sizes of "
                    "textures in title memory are estimated");
        }
        return f;
    }();
    if (!create) {
        return false;
    }
    XG_RESOURCE_DESC desc;
    static_assert(sizeof desc == 56, "the library's description is expected to mirror D3D12_RESOURCE_DESC");
    memcpy(&desc, d3d12_resource_desc, sizeof desc);
    XGTextureAddressComputer* computer = nullptr;
    HRESULT hr = create(&desc, &computer);
    if (FAILED(hr) || !computer) {
        static volatile long said;
        if (_InterlockedIncrement(&said) <= 4) {
            xl::log("d3d12_xs: xg_xs refuses a texture description (dimension %d, %llu x %u, format %d, flags %#x): %#lx",
                    (int)desc.Dimension, desc.Width, desc.Height, (int)desc.Format, (unsigned)desc.MiscFlags, hr);
        }
        return false;
    }
    *size = computer->GetResourceSizeBytes();
    *alignment = computer->GetResourceBaseAlignmentBytes();
    computer->Release();
    return true;
}
XG_RESOURCE_DESC clean_xg_desc(const void* d3d12_resource_desc) {
    const XG_RESOURCE_DESC* in = (const XG_RESOURCE_DESC*)d3d12_resource_desc;
    static_assert(sizeof *in == 56, "the library's description is expected to mirror D3D12_RESOURCE_DESC");
    XG_RESOURCE_DESC out{};   // zeroes compiler padding at [4..7] and [52..55]
    out.Dimension = in->Dimension;
    out.Alignment = in->Alignment;
    out.Width = in->Width;
    out.Height = in->Height;
    out.DepthOrArraySize = in->DepthOrArraySize;
    out.MipLevels = in->MipLevels;
    out.Format = in->Format;
    out.SampleDesc = in->SampleDesc;
    out.Layout = in->Layout;
    out.MiscFlags = in->MiscFlags;
    return out;
}
}  // namespace

// Size and base alignment of a texture as the console lays it out; false when the library is missing or refuses
// the description (the caller then falls back to the plain size of the texels).
bool xg_layout(const void* d3d12_resource_desc, uint64_t* size, uint64_t* alignment) {
    const XG_RESOURCE_DESC clean = clean_xg_desc(d3d12_resource_desc);
    const uint8_t* d = (const uint8_t*)&clean;
    const uint64_t hash = desc_hash(d);
    for (uint32_t i = (uint32_t)(hash >> 40) & (kLayouts - 1), n = 0; n < kLayouts; i = (i + 1) & (kLayouts - 1), n++) {
        const uint64_t h = g_layouts[i].hash.load(std::memory_order_acquire);
        if (!h) {
            break;
        }
        if (h == hash && !memcmp(g_layouts[i].desc, d, 56)) {
            g_layout_hits.fetch_add(1, std::memory_order_relaxed);
            *size = g_layouts[i].size;
            *alignment = g_layouts[i].alignment;
            return g_layouts[i].ok;
        }
    }
    g_layout_misses.fetch_add(1, std::memory_order_relaxed);
    uint64_t s = 0, a = 0;
    const bool ok = layout_asked(&clean, &s, &a);
    AcquireSRWLockExclusive(&g_layouts_lock);
    if (g_layouts_n < kLayouts * 3 / 4) {
        uint32_t i = (uint32_t)(hash >> 40) & (kLayouts - 1);
        bool there = false;
        for (;; i = (i + 1) & (kLayouts - 1)) {
            const uint64_t h = g_layouts[i].hash.load(std::memory_order_relaxed);
            if (!h) {
                break;
            }
            if (h == hash && !memcmp(g_layouts[i].desc, d, 56)) {
                there = true;   // another thread asked the same meanwhile
                break;
            }
        }
        if (!there) {
            memcpy(g_layouts[i].desc, d, 56);
            g_layouts[i].size = s;
            g_layouts[i].alignment = a;
            g_layouts[i].ok = ok;
            g_layouts[i].hash.store(hash, std::memory_order_release);
            g_layouts_n++;
        }
    } else {
        g_layout_full.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_layouts_lock);
    *size = s;
    *alignment = a;
    return ok;
}

void xg_layout_log() {
    xl::log("d3d12_xs layout library: answers by description cached %u (hits %llu, asked %llu, table full %llu)",
            g_layouts_n, g_layout_hits.load(), g_layout_misses.load(), g_layout_full.load());
}

}  // namespace xs
