#pragma once
#include "xs.h"

namespace xs::dred {
// Descriptor writes are mirrored as CPU metadata only. Never read a shader-visible heap or
// retain a resource reference on behalf of a descriptor. Token zero means untracked.
struct View {
    uintptr_t object, counter;
    uint64_t life, counter_life, first, width, version, title_bytes_at;
    uint32_t elements, stride, flags, format, mapping, dimension, kind;
    uint32_t twin;     // a view of a depth twin or stencil home: the title's depth format | the twin's host format << 16
    uint32_t words[10]; // original host view union, including mip/slice/plane information
};
uint64_t stamp();
void stats();
void register_range(SIZE_T base, UINT count, UINT stride);
uint64_t destroyed_at(uint64_t id); // 0 live, UINT64_MAX unknown
inline uint64_t destroyed_at(const View& view) { return destroyed_at(view.life); }
void write(host::D3D12_CPU_DESCRIPTOR_HANDLE at, host::ID3D12Resource* object,
           const host::D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t title_bytes_at = 0, uint32_t twin = 0);
void write(host::D3D12_CPU_DESCRIPTOR_HANDLE at, host::ID3D12Resource* object,
           const host::D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, host::ID3D12Resource* counter = nullptr,
           uint64_t title_bytes_at = 0, uint32_t twin = 0);
void copy(UINT n, host::D3D12_CPU_DESCRIPTOR_HANDLE dest, host::D3D12_CPU_DESCRIPTOR_HANDLE source, UINT step);
void copy_ranges(UINT nd, const host::D3D12_CPU_DESCRIPTOR_HANDLE* dest, const UINT* dn, UINT ns,
                 const host::D3D12_CPU_DESCRIPTOR_HANDLE* from, const UINT* sn, UINT step);
void forget(const DescriptorHeap* heap);
void forget_range(SIZE_T base, SIZE_T mirror = 0);
View read(SIZE_T at);
View bound_view(const List* list, bool compute, uint32_t parameter, uint32_t slot);
void print(const View& view, uint64_t submitted, uint64_t observed);
} // namespace xs::dred
