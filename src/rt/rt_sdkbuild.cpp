// bvh_build.exe: console BVHs (format version 6) of the bench scenes, built by the console SDK's own builder.
//
// The SDK ships PC builds of the console's device library and user-mode driver (gdkx-ref\sdk\devpctools). Their
// D3D12CreateDevice gives an offline device whose command lists run acceleration-structure builds at once on the
// CPU, with CPU addresses as GPU addresses (the SDK's offline ray tracing sample works this way). We load those
// DLLs from the SDK folder at run time (never copied) and build every bench scene in several flag variants into
// the arena (rt_arena.h), then save each arena to a file outside the tree (SDK output: never commit).
// Compiled against the SDK's d3d12_xs.h (from its folder, with /I), so it is a program of its own: the host-side
// tests use the public d3d12.h, and the two headers do not mix.
//
// Usage: rt_sdkbuild [out folder]      (default: arena_dir())
#include <d3d12_xs.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "rt_arena.h"
#include "rt_scene.h"

using namespace xl::rt;

namespace {

const wchar_t* kSdkBin = L"C:\\gulfstream-work\\gdkx-ref\\sdk\\devpctools";

// builder scratch lies above everything the files keep
constexpr uint64_t kScratchAt = 160ull << 20, kScratchSize = 32ull << 20;

struct Bump {
    uint8_t* base;
    uint64_t top = 0;
    uint64_t alloc(uint64_t bytes, uint64_t align = 256) {
        top = (top + align - 1) & ~(align - 1);
        uint64_t at = kArenaBase + top;
        top += bytes;
        if (top > kScratchAt) { std::fprintf(stderr, "bvh_build: arena full\n"); std::exit(2); }
        return at;
    }
    void* ptr(uint64_t va) { return base + (va - kArenaBase); }
};

struct Variant { const char* name; D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags; bool compact, update; };

int build_scene(ID3D12Device5* dev, ID3D12GraphicsCommandList6* cl, const Scene& s, const Variant& var, uint8_t* arena,
                const std::string& dir) {
    std::memset(arena, 0, size_t(kScratchAt + kScratchSize));
    Bump bump{arena};
    ArenaInfo info;
    info.scene = s.name;
    info.variant = var.name;
    const uint64_t scratch_size = kScratchSize, scratch = kArenaBase + kScratchAt;
    for (const Blas& b : s.blases) {
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> gd;
        for (const Geometry& g : b.geoms) {
            uint64_t vb = bump.alloc(g.v.size() * 4, 16);
            std::memcpy(bump.ptr(vb), g.v.data(), g.v.size() * 4);
            uint64_t ib = bump.alloc(g.idx.size() * 4, 16);
            if (g.idx16) {
                uint16_t* p = static_cast<uint16_t*>(bump.ptr(ib));
                for (size_t i = 0; i < g.idx.size(); ++i) p[i] = uint16_t(g.idx[i]);
            } else {
                std::memcpy(bump.ptr(ib), g.idx.data(), g.idx.size() * 4);
            }
            D3D12_RAYTRACING_GEOMETRY_DESC d = {};
            d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            d.Flags = g.opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            d.Triangles.IndexBuffer = ib;
            d.Triangles.IndexCount = UINT(g.idx.size());
            d.Triangles.IndexFormat = g.idx16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
            d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            d.Triangles.VertexCount = UINT(g.v.size() / 3);
            d.Triangles.VertexBuffer.StartAddress = vb;
            d.Triangles.VertexBuffer.StrideInBytes = 12;
            gd.push_back(d);
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = {};
        bd.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bd.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bd.Inputs.Flags = var.flags;
        bd.Inputs.NumDescs = UINT(gd.size());
        bd.Inputs.pGeometryDescs = gd.data();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = {};
        dev->GetRaytracingAccelerationStructurePrebuildInfo(&bd.Inputs, &pi);
        if (!pi.ResultDataMaxSizeInBytes || pi.ScratchDataSizeInBytes > scratch_size) {
            std::fprintf(stderr, "bvh_build: %s/%s: prebuild says %llu / %llu\n", s.name.c_str(), var.name, pi.ResultDataMaxSizeInBytes,
                         pi.ScratchDataSizeInBytes);
            return 1;
        }
        uint64_t dst = bump.alloc(pi.ResultDataMaxSizeInBytes);
        bd.DestAccelerationStructureData = dst;
        bd.ScratchAccelerationStructureData = scratch;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE_DESC cur = {};
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC comp = {};
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pb[2] = {
            {reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(&cur), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE},
            {reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(&comp), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE}};
        // one post-build request per call: two at once stop the offline driver (the SDK sample notes the same)
        cl->BuildRaytracingAccelerationStructure(&bd, 1, var.compact ? pb + 1 : pb);
        if (var.compact) cur.CurrentSizeInBytes = comp.CompactedSizeInBytes;
        uint64_t size = cur.CurrentSizeInBytes;
        if (var.update) {
            // an in-place update from the same geometry (what a refit of an unchanged mesh does)
            bd.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            bd.SourceAccelerationStructureData = dst;
            cl->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
        }
        if (var.compact) {
            uint64_t cdst = bump.alloc(comp.CompactedSizeInBytes);
            cl->CopyRaytracingAccelerationStructure(cdst, dst, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
            std::memset(bump.ptr(dst), 0xCD, pi.ResultDataMaxSizeInBytes);  // the source is dead: poison it
            dst = cdst;
            size = comp.CompactedSizeInBytes;
        }
        info.blas.push_back({dst, size});
    }
    // No top level here: the offline device stops the process (fast fail) in its top-level prebuild query
    // (tried with and without instance descriptions, flags 0 / fast trace / allow update). Top levels are built
    // by our own builder (rt_walk.cpp, build_tlas) when a test loads the arena.
    info.tlas = 0;
    info.tlas_size = 0;
    info.used = bump.top;
    std::string path = dir + "\\" + s.name + "." + var.name + ".bvh";
    if (!arena_save(path, info, arena)) {
        std::fprintf(stderr, "bvh_build: cannot write %s\n", path.c_str());
        return 1;
    }
    uint64_t blas_bytes = 0;
    for (auto& b : info.blas) blas_bytes += b.size;
    std::printf("bvh_build: %-6s %-8s %zu bottom levels, %7llu bytes -> %s\n", s.name.c_str(), var.name,
                info.blas.size(), (unsigned long long)blas_bytes, path.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    std::string dir = argc > 1 ? argv[1] : arena_dir();
    CreateDirectoryA("C:\\gulfstream-work\\xl-scratch\\rt2", nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    SetDllDirectoryW(kSdkBin);
    std::wstring lib = std::wstring(kSdkBin) + L"\\d3d12_xs.dll";
    HMODULE m = LoadLibraryW(lib.c_str());
    if (!m) { std::fprintf(stderr, "bvh_build: the SDK's d3d12_xs.dll (PC build) does not load (%lu)\n", GetLastError()); return 1; }
    using Create = HRESULT(D3DAPI*)(IGraphicsUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto create = reinterpret_cast<Create>(GetProcAddress(m, "D3D12CreateDevice"));
    ID3D12Device5* dev = nullptr;
    HRESULT hr = create ? create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device5), reinterpret_cast<void**>(&dev)) : E_FAIL;
    if (FAILED(hr) || !dev) { std::fprintf(stderr, "bvh_build: offline device: %#lx\n", hr); return 1; }
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList6* cl = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_GRAPHICS_PPV_ARGS(&al))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_GRAPHICS_PPV_ARGS(&cl)))) {
        std::fprintf(stderr, "bvh_build: command list\n");
        return 1;
    }
    uint8_t* arena = arena_map();
    if (!arena) { std::fprintf(stderr, "bvh_build: the arena address %llx is taken\n", (unsigned long long)kArenaBase); return 1; }
    const Variant variants[] = {
        {"trace", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE, false, false},
        {"build", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD, false, false},
        {"memory", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY, false, false},
        {"update", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE, false, true},
        // no "compact" variant: the offline driver reports the compacted size but stops the process in the
        // compacting copy (two attempts; the copy path stays for a later SDK)
    };
    int fails = 0;
    for (const Scene& s : bench_scenes())
        for (const Variant& v : variants) fails += build_scene(dev, cl, s, v, arena, dir);
    cl->Release();
    al->Release();
    dev->Release();
    arena_unmap();
    std::printf("bvh_build: %s\n", fails ? "FAILED" : "done");
    return fails ? 1 : 0;
}
