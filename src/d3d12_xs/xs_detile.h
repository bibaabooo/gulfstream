// d3d12_xs: de-tiling the console's texture layouts at memory speed (docs\unified-memory-design.md D8, README
// "Textures": the weak point was xg_xs CopyFromSubresource at 72-173 MiB/s).
//
// The console GPU's swizzle modes (docs: features\graphics\scarlett-tex-layouts.md) place an element by a block
// index (rows of blocks of 256 B, 4 KiB or 64 KiB, added) and, inside the block, by bits of x, y, z that are XORed
// together (micro-tiling, and for the _X / _T modes pipe bits XORed with higher coordinate bits). So the byte offset
// of element (x, y, z, slice) of one mip level is
//     offset = (C & ~m) + hi(X[x]) + hi(Y[y]) + hi(Z[z]) + hi(S[slice]) + ((C & m) ^ lo(X[x]) ^ lo(Y[y]) ^ ...)
// with m = block bytes - 1 (0 for LINEAR, where everything adds), hi = entry & ~m, lo = entry & m, and four small
// tables of one 32-bit entry per coordinate value. A plan holds these tables for every mip level. They are not
// written from a description of the hardware: they are READ from the console SDK's own layout library (xg_xs,
// GetTexelElementOffsetBytes along each axis, once per distinct description) and the separability is then CHECKED
// against the library at sample points of every level and slice; a description that does not check out gets no plan
// (the caller falls back to the library's CopyFromSubresource, counted). The test (test\detile_test.cpp) compares
// whole textures byte for byte against CopyFromSubresource over every supported mode, element size, mip chain,
// array and odd size.
//
// The copy walks the OUTPUT row by row (so that it can write straight into write-combined staging: sequential
// stores), reading the largest run of consecutive bytes the layout has (typically 16 bytes) per table lookup.
//
// Different from the archived layer and from XCL (which carry hand-written swizzle equations per mode and element
// size, as the hardware documentation of a related GPU family has them): nothing here encodes a mode; the tables
// come from the SDK's library, so a mode or a console revision the library knows is covered without code, and a
// layout the separable form cannot express is refused instead of de-tiled wrongly.
#pragma once
#include <cstddef>
#include <cstdint>

namespace xs::detile {

struct Mip {
    uint32_t w, h, d;          // elements to copy (unpadded: what CopyFromSubresource writes), depth for volumes
    uint32_t slices;           // array slices (1 for volumes)
    uint32_t x, y, z, s;       // where the mip's tables start in Plan::table
    uint64_t c;                // offset of element (0, 0, 0, slice 0) from the resource's base
    uint32_t mask;             // in-block bits (block bytes - 1), 0 when every coordinate only adds (LINEAR)
    uint32_t run;              // elements per contiguous run (1, 2, 4, ... or w for LINEAR)
    uint8_t mode;              // the swizzle mode (for the counters only)
};

struct Plan {
    uint32_t bpe;              // bytes per element (a BC block is one element)
    uint32_t mips, slices;     // mips per slice; slices (array size; 1 for volumes)
    uint32_t dimension;        // 2 TEXTURE1D, 3 TEXTURE2D, 4 TEXTURE3D (D3D12 numbering)
    uint64_t size;             // the resource's size in title memory
    uint64_t bytes;            // this plan's own memory (header + tables)
    Mip mip[15];
    uint32_t* table;
};

// A plan for a D3D12 / XG resource description (the two are the same 56 bytes), or null with the reason in `why`.
// `checks`, if given, receives how many sample points were compared against the library.
Plan* plan_make(const void* resource_desc, char* why, size_t why_size, uint32_t* checks = nullptr);
void plan_free(Plan* plan);

// De-tiles rows [first, first + count) of one subresource (mip `mip` of slice `slice`) from the tiled resource at
// `tiled` (its base address) into `out` (the subresource's first byte; row y of depth slice z at
// out + z * slice_pitch + y * row_pitch). Rows are numbered over all depth slices: r = z * h + y.
void copy_rows(const Plan& plan, uint32_t mip, uint32_t slice, const uint8_t* tiled, uint8_t* out, uint32_t row_pitch,
               uint64_t slice_pitch, uint32_t first, uint32_t count);

// The library's loader (xg_xs.dll beside the title): null when it is not there.
typedef long(__cdecl* CreateComputerFn)(const void* desc, void** computer);
CreateComputerFn xg_create();

}  // namespace xs::detile
