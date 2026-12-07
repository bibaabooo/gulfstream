// A typed 32-bit single-channel UAV (R32_UINT, R32_SINT, R32_FLOAT), a structured UAV and a raw UAV can describe the same
// bytes: on the console a buffer descriptor is a base, a size and a stride or
// format, and a program that reads it raw reads those bytes (raw accesses ignore the format: the three typed formats
// have the same geometry, stride 4 and a count of elements, so their aliases are equally exact; U2 of the 2026-12-03
// audit. Wider or narrower formats have another stride and stay refused as unsupported). Where the
// host view of an entry is typed 32-bit or structured (a structured view that
// keeps its counter; the device module writes the others raw at once), keep a
// raw view of the same bytes beside it: first byte FirstElement * element size,
// NumElements * element size / 4 words, no counter (translations have no
// counter operations: GDS is refused by the translator, and the counter's own
// bytes are not part of the view). Only pages where the title made such a view
// get an alternate CPU descriptor or a reason the alias could not be made.
#include "xs_dred_views.h"
#include "xs_buffer_uav.h"
#include "xs_dword_view.h"
// Translator 118 (nullview): the device writes every structured (with or without a counter), raw and R32_TYPELESS view
// as a dword view (xs_dword_view.h), which the translations read directly: no alias. Aliases remain for typed 32-bit
// views (R32_UINT / SINT / FLOAT) and for the stride-S view of the XL_PLACED_STRUCTURED_RAW=0 control; an alias is a
// dword view itself (stride 4 at any 4-byte start: the 16-byte refusals "base below 16-byte alignment" are gone).
#include <algorithm>
namespace xs {
constexpr unsigned slots = 256;
struct AliasPage {
    host::ID3D12DescriptorHeap* heap;
    std::atomic<SIZE_T> first;
    RawUav kind[slots];
};
struct AliasDirectory {
    uint32_t count;
    std::atomic<AliasPage*> pages[1];
};
static std::atomic<uint64_t> alias_heaps, alias_max, alias_writes, alias_copies, alias_structured, alias_title_null;
// XL_TITLE_NULL_ALIAS=0: a title null typed buffer UAV read raw stays refused (unbacked), the order before 2026-12-05;
// control of xstest --raw-outputs case 10 only.
static bool title_null_alias() {
    static const bool on = [] {
        wchar_t v[8];
        return !(GetEnvironmentVariableW(L"XL_TITLE_NULL_ALIAS", v, 8) && v[0] == L'0');
    }();
    return on;
}
void dword_alias_written();   // xs_device.cpp (the dword views counted by origin)
static AliasPage* get_page(DescriptorHeap* h, uint32_t i, bool create) {
    bool inline_directory = h->count <= slots;
    auto* d = h->alias_directory.load(std::memory_order_acquire);
    uint32_t n = i / slots;
    auto* page = inline_directory ? &h->alias_inline : d ? &d->pages[n] : nullptr;
    AliasPage* p = page ? page->load(std::memory_order_acquire) : nullptr;
    if (p || !create) return p;
    AcquireSRWLockExclusive(&h->alias_lock);
    d = h->alias_directory.load(std::memory_order_relaxed);
    if (!inline_directory && !d) {
        uint32_t count = (h->count + slots - 1) / slots;
        size_t bytes = offsetof(AliasDirectory, pages) + count * sizeof(d->pages[0]);
        d = static_cast<AliasDirectory*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (d) {
            d->count = count;
            mem::rows[mem::R_RECORDS].grow(bytes);
            h->alias_directory.store(d, std::memory_order_release);
        }
    }
    page = inline_directory ? &h->alias_inline : d ? &d->pages[n] : nullptr;
    if (page) {
        p = page->load(std::memory_order_relaxed);
        if (!p) {
            p = pool_new<AliasPage>();
            if (!p) {
                h->alias_failed = true;
                ReleaseSRWLockExclusive(&h->alias_lock);
                return nullptr;
            }
            page->store(p, std::memory_order_release);
        }
    }
    if (!p) h->alias_failed = true;
    ReleaseSRWLockExclusive(&h->alias_lock);
    return p;
}
static SIZE_T alias_heap(DescriptorHeap* h, AliasPage* p, uint32_t entry) {
    SIZE_T first = p->first.load(std::memory_order_acquire);
    if (first) return first;
    AcquireSRWLockExclusive(&h->alias_lock);
    first = p->first.load(std::memory_order_relaxed);
    if (!first && !h->alias_failed) {
        host::D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.NumDescriptors = (std::min)(slots, h->count - (entry / slots) * slots);
        desc.Type = host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        if (SUCCEEDED(g_host.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&p->heap)))) {
            first = p->heap->GetCPUDescriptorHandleForHeapStart().ptr;
            if (g_dred_markers) dred::register_range(first, desc.NumDescriptors, h->host_increment);
            p->first.store(first, std::memory_order_release);
            uint64_t live = ++alias_heaps, high = alias_max.load();
            while (live > high && !alias_max.compare_exchange_weak(high, live)) {}
            counters.mirror_descriptors += desc.NumDescriptors;
        } else {
            h->alias_failed = true;
        }
    }
    ReleaseSRWLockExclusive(&h->alias_lock);
    return first;
}
void alias_forget(DescriptorHeap* h) {
    auto* d = h->alias_directory.load();
    if (!d && !h->alias_inline) return;
    for (uint32_t i = 0; i < (d ? d->count : 1); ++i) {
        if (auto* p = d ? d->pages[i].load() : h->alias_inline.load()) {
            if (p->heap) {
                if (g_dred_markers) dred::forget_range(p->first.load(std::memory_order_relaxed));
                p->heap->Release();
                --alias_heaps;
                counters.mirror_descriptors -= (std::min)(slots, h->count - i*slots);
            }
            pool_delete(p);
        }
    }
    if (d) {
        mem::rows[mem::R_RECORDS].grow(-int64_t(offsetof(AliasDirectory, pages) + d->count * sizeof(d->pages[0])));
        VirtualFree(d, 0, MEM_RELEASE);
    }
    xl::log("d3d12_xs raw UAV alias CPU heaps live %llu peak %llu (up to %u entries each), descriptors made %llu (of "
            "structured views %llu) copied %llu; null dword aliases of the title's null typed views %llu",
            alias_heaps.load(), alias_max.load(), slots, alias_writes.load(), alias_structured.load(), alias_copies.load(),
            alias_title_null.load());
}
void alias_clear(DescriptorHeap* h, uint32_t i, uint32_t count) {
    if (i >= h->count) return;
    count = (std::min)(count,h->count-i);
    while (count) {
        uint32_t n = (std::min)(count, slots - i % slots);
        if (auto* p = get_page(h, i, false)) memset(p->kind + i % slots, 0, n);
        count -= n;
        i += n;
    }
}
RawUav alias_lookup(DescriptorHeap* h, uint32_t i, host::D3D12_CPU_DESCRIPTOR_HANDLE* cpu) {
    if (i >= h->count) return RawUav::Extent;
    if (h->alias_failed) return RawUav::Capacity;
    // The entry's publication before and after its alias kind (AUDIT-fable-3 NIT: it was read only before): writers move it
    // before they clear or write the alias, so an unchanged publication means the kind read is that publication's.
    const uint32_t before = descriptor_publication(h, i);
    if (descriptor_buffer_uav_invalid(h, i)) return RawUav::Identity;
    RawUav kind = RawUav::Original;
    if (auto* p = get_page(h, i, false)) {
        kind = p->kind[i % slots];
        if (cpu && kind == RawUav::Alias)
            cpu->ptr = p->first.load(std::memory_order_acquire) + SIZE_T(i % slots) * h->host_increment;
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);   // (the kind is read before the second look)
    if (descriptor_publication(h, i) != before) return RawUav::Identity;
    return kind;
}
void alias_write(DescriptorHeap* h, uint32_t i, host::ID3D12Resource* buffer,
                 const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& view, RawUav failure, bool title_null) {
    // (XL_RAW_ALIAS_U2=0, control of xstest --raw-outputs case 10 only: the refusals before U2, raw_alias_before_u2)
    const bool before_u2 = raw_alias_before_u2();
    const bool typed = (view.Format == host::DXGI_FORMAT_R32_UINT ||
                        (!before_u2 && (view.Format == host::DXGI_FORMAT_R32_SINT || view.Format == host::DXGI_FORMAT_R32_FLOAT))) &&
                       !view.Buffer.StructureByteStride;
    const bool structured = view.Format == host::DXGI_FORMAT_UNKNOWN && view.Buffer.StructureByteStride &&
                            !dword_view(view);
    if (failure == RawUav::Original) {
        // A dword view needs no alias, also a null one (the title's null view: no resource; U2: before uavproof it was
        // left to the host's null raw view, and no difference to the console's empty descriptor is known). A view of a
        // dword kind the device could not back comes with failure Unbacked (or its rule's reason), not Original.
        if (before_u2 && !buffer) failure = RawUav::Unbacked;
        else if (dword_view(view)) return;   // (also with a counter: the translations have no counter operations, M1)
        else if (!buffer && title_null && title_null_alias()) {
            // The title's own null buffer UAV of a typed format (world run w1 of 2026-12-05: R32_UINT null views in the
            // raw UAV slots of the lighting chain's ExecuteIndirect programs, 23645965ef1c8696 and others). The console's
            // null buffer descriptor has no records whatever its format, so a raw access reads 0 and a store or atomic
            // goes nowhere: exactly a null dword view (GATE-fable.md F: reads 0, stores and atomics no-ops, 0 debug-layer
            // messages). The alias is that null dword view.
            auto* p = get_page(h, i, true);
            if (!p) return;
            p->kind[i % slots] = RawUav::Unbacked;   // (until the alias is written: a failed alias heap refuses)
            const SIZE_T first = alias_heap(h, p, i);
            if (!first) return;
            host::D3D12_UNORDERED_ACCESS_VIEW_DESC null_view;
            null_dword_uav(&null_view);
            host::D3D12_CPU_DESCRIPTOR_HANDLE cpu{first + SIZE_T(i % slots) * h->host_increment};
            g_host.device->CreateUnorderedAccessView(nullptr, nullptr, &null_view, cpu);
            if (g_dred_markers) dred::write(cpu, nullptr, &null_view);
            p->kind[i % slots] = RawUav::Alias;
            ++alias_title_null;
            dword_alias_written();
            return;
        }
        else if (!buffer || !view.Buffer.NumElements) failure = RawUav::Unbacked;
        else if (!structured && view.Buffer.CounterOffsetInBytes) failure = RawUav::Counter;
        else if ((!typed && !structured) || view.Buffer.Flags) failure = RawUav::Unsupported;
    }
    auto* p = get_page(h, i, true);
    if (!p) return;
    auto& kind = p->kind[i % slots];
    kind = failure;
    if (failure != RawUav::Original) return;
    auto raw = view;
    const RawUav span = raw_uav_span(view.Buffer.FirstElement, view.Buffer.NumElements,
                                   structured ? view.Buffer.StructureByteStride : 4u, buffer->GetDesc().Width,
                                   &raw.Buffer.FirstElement, &raw.Buffer.NumElements);
    if (span != RawUav::Alias) {
        kind = span;
        return;
    }
    raw.Buffer.StructureByteStride = 4;   // a dword view (translator 118)
    raw.Buffer.CounterOffsetInBytes = 0;
    raw.Format = host::DXGI_FORMAT_UNKNOWN;
    raw.Buffer.Flags = host::D3D12_BUFFER_UAV_FLAG_NONE;
    const SIZE_T first = alias_heap(h, p, i);
    if (!first) return;
    host::D3D12_CPU_DESCRIPTOR_HANDLE cpu{first + SIZE_T(i % slots) * h->host_increment};
    g_host.device->CreateUnorderedAccessView(buffer, nullptr, &raw, cpu);
    if (g_dred_markers) dred::write(cpu, buffer, &raw);
    kind = RawUav::Alias;
    ++alias_writes;
    dword_alias_written();
    if (structured) ++alias_structured;
}
void alias_copy(DescriptorHeap* dst, uint32_t di, DescriptorHeap* src, uint32_t si, uint32_t count) {
    if (src->alias_failed) { dst->alias_failed = true; return; }
    for (uint32_t i = 0; i < count; ++i) {
        auto* source = get_page(src, si + i, false);
        if (!source) continue;
        const RawUav kind = source->kind[(si + i) % slots];
        if (kind == RawUav::Original) continue;
        auto* p = get_page(dst, di+i, true);
        if (!p) return;
        uint32_t j = (di+i) % slots;
        if (kind == RawUav::Alias) {
            const SIZE_T first = alias_heap(dst, p, di + i);
            if (!first) return;
            const host::D3D12_CPU_DESCRIPTOR_HANDLE from{
                source->first.load(std::memory_order_acquire) + SIZE_T((si + i) % slots) * src->host_increment};
            host::D3D12_CPU_DESCRIPTOR_HANDLE to{first + SIZE_T(j) * dst->host_increment};
            g_host.device->CopyDescriptorsSimple(1, to, from, host::D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (g_dred_markers) dred::copy(1, to, from, dst->host_increment);
            ++alias_copies;
        }
        p->kind[j] = kind;
    }
}
}
