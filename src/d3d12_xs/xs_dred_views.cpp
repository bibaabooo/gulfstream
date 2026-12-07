#include "xs_dred_views.h"
#include <algorithm>
#include <memory>
#include <vector>

namespace xs::dred {
namespace {
// All host entries (including the mirror and bind ring) refer to immutable view descriptions.
// Copies share a payload. A last overwrite returns its payload to the free list. If the cap
// is hit the slot is marked unknown and counted. Host descriptors stay opaque.
constexpr size_t capacity = 1u << 18;
struct Slot {
    uint64_t revision;
    uint32_t payload;
};
struct Range {
    SIZE_T base;
    UINT count, stride;
    std::unique_ptr<Slot[]> slots;
};
struct Payload {
    View v;
    uint32_t refs, next;
};
struct State {
    std::vector<Range> ranges;
    std::vector<Payload> payloads{1};
    std::unique_ptr<std::atomic<uint64_t>[]> deaths{new std::atomic<uint64_t>[capacity] {}};
    uint32_t free = 0;
    size_t slots = 0;
    std::atomic<uint64_t> replacements{}, writes{}, copied{};
};
State& state() {
    static State s;
    return s;
}
SRWLOCK slots_lock = SRWLOCK_INIT, identity_lock = SRWLOCK_INIT;
std::atomic<uint64_t> serial{}, identities{};
const GUID life_guid = {0x9fd4cd6f, 0xbba9, 0x4170, {0x87, 0x9d, 0xbb, 0xe4, 0x29, 0x50, 0x47, 0x6d}};
Slot* find_slot(SIZE_T address) {
    auto& ranges = state().ranges;
    auto it = std::upper_bound(ranges.begin(), ranges.end(), address, [](SIZE_T p, const Range& r) { return p < r.base; });
    if (it == ranges.begin())
        return nullptr;
    const Range& r = *--it;
    const SIZE_T delta = address - r.base, i = delta / r.stride;
    return i < r.count && !(delta % r.stride) ? &r.slots[i] : nullptr;
}
void drop(uint32_t id) {
    auto& s = state();
    if (id && --s.payloads[id].refs == 0) {
        s.payloads[id].next = s.free;
        s.free = id;
    }
}
void assign(Slot& slot, uint32_t id) {
    if (id)
        ++state().payloads[id].refs;
    drop(slot.payload);
    slot = {stamp(), id};
}
// Pack the identity in the upper half and its destruction sequence in the lower half.
// After 2^32 observations, or on history loss, report unknown.
void CALLBACK destroyed(void* ctx) {
    const auto id = reinterpret_cast<uintptr_t>(ctx);
    const uint64_t when = stamp();
    auto& slot = state().deaths[id % capacity];
    uint64_t expected = id << 32;
    slot.compare_exchange_strong(expected, (id << 32) | (when <= UINT32_MAX ? when : UINT32_MAX));
}
uint64_t identity(host::ID3D12Resource* r) {
    if (!r)
        return 0;
    uint64_t id = 0;
    UINT bytes = sizeof(id);
    if (SUCCEEDED(r->GetPrivateData(life_guid, &bytes, &id)))
        return id;
    AcquireSRWLockExclusive(&identity_lock);
    bytes = sizeof(id);
    if (FAILED(r->GetPrivateData(life_guid, &bytes, &id))) {
        host::ID3DDestructionNotifier* n = nullptr;
        if (SUCCEEDED(r->QueryInterface(__uuidof(host::ID3DDestructionNotifier), (void**)&n))) {
            id = ++identities;
            UINT cookie;
            if (id > UINT32_MAX || FAILED(n->RegisterDestructionCallback(destroyed, (void*)(uintptr_t)id, &cookie))) {
                id = 0;
            } else {
                state().deaths[id % capacity].store(id << 32);
            }
            n->Release();
        }
        r->SetPrivateData(life_guid, sizeof(id), &id);
    }
    ReleaseSRWLockExclusive(&identity_lock);
    return id;
}
void put(SIZE_T at, const View& v) {
    Slot* slot = find_slot(at);
    if (!slot)
        return;
    auto& s = state();
    // Reuse a descriptor's own storage if it has never been copied.
    if (slot->payload && s.payloads[slot->payload].refs == 1) {
        s.payloads[slot->payload].v = v;
        slot->revision = stamp();
        return;
    }
    uint32_t id = s.free;
    if (id)
        s.free = s.payloads[id].next;
    else if (s.payloads.size() < (1u << 20)) {
        id = (uint32_t)s.payloads.size();
        s.payloads.emplace_back();
    }
    if (id)
        s.payloads[id] = {v, 0, 0};
    else
        ++s.replacements;
    assign(*slot, id);
}
View get(SIZE_T at) {
    const Slot* slot = find_slot(at);
    View v{};
    if (slot) {
        if (slot->payload)
            v = state().payloads[slot->payload].v;
        v.version = slot->revision;
    }
    return v;
}
// D3D12 ignores inactive union bytes. In particular a Texture2D UAV has only two
// meaningful words; copying its full union would print unrelated caller stack data.
size_t view_bytes(const host::D3D12_SHADER_RESOURCE_VIEW_DESC& d) {
    switch (d.ViewDimension) {
    case host::D3D12_SRV_DIMENSION_BUFFER: return offsetof(decltype(d.Buffer), Flags) + sizeof(d.Buffer.Flags);
    case host::D3D12_SRV_DIMENSION_TEXTURE1D: return sizeof(d.Texture1D);
    case host::D3D12_SRV_DIMENSION_TEXTURE1DARRAY: return sizeof(d.Texture1DArray);
    case host::D3D12_SRV_DIMENSION_TEXTURE2D: return sizeof(d.Texture2D);
    case host::D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return sizeof(d.Texture2DArray);
    case host::D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: return sizeof(d.Texture2DMSArray);
    case host::D3D12_SRV_DIMENSION_TEXTURE3D: return sizeof(d.Texture3D);
    case host::D3D12_SRV_DIMENSION_TEXTURECUBE: return sizeof(d.TextureCube);
    case host::D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return sizeof(d.TextureCubeArray);
    case host::D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE: return sizeof(d.RaytracingAccelerationStructure);
    default: return 0;
    }
}
size_t view_bytes(const host::D3D12_UNORDERED_ACCESS_VIEW_DESC& d) {
    switch (d.ViewDimension) {
    case host::D3D12_UAV_DIMENSION_BUFFER: return offsetof(decltype(d.Buffer), Flags) + sizeof(d.Buffer.Flags);
    case host::D3D12_UAV_DIMENSION_TEXTURE1D: return sizeof(d.Texture1D);
    case host::D3D12_UAV_DIMENSION_TEXTURE1DARRAY: return sizeof(d.Texture1DArray);
    case host::D3D12_UAV_DIMENSION_TEXTURE2D: return sizeof(d.Texture2D);
    case host::D3D12_UAV_DIMENSION_TEXTURE2DARRAY: return sizeof(d.Texture2DArray);
    case host::D3D12_UAV_DIMENSION_TEXTURE3D: return sizeof(d.Texture3D);
    default: return 0;
    }
}
template <class D> void save(SIZE_T at, host::ID3D12Resource* r, const D* d, UINT kind, host::ID3D12Resource* counter = nullptr, uint64_t title_bytes_at = 0, uint32_t twin = 0) {
    View v{};
    v.kind = kind;
    v.twin = r ? twin : 0;
    v.title_bytes_at = r ? title_bytes_at : 0;
    v.object = (uintptr_t)r;
    if (counter) {
        v.counter = (uintptr_t)counter;
        v.counter_life = identity(counter);
    }
    if (r) {
        struct ResourceInfo {
            uintptr_t address;
            uint64_t life, width;
        };
        static thread_local ResourceInfo recent[16]{};
        ResourceInfo& info = recent[(v.object >> 6) & 15];
        if (info.address != v.object || !info.life ||
            state().deaths[info.life % capacity].load(std::memory_order_acquire) != (info.life << 32)) {
            info = {v.object, identity(r), r->GetDesc().Width};
        }
        v.life = info.life;
        v.width = info.width;
    }
    if (d) {
        v.format = d->Format;
        v.dimension = d->ViewDimension;
        const auto offset = offsetof(D, Buffer);
        static_assert(sizeof(D) - offset <= sizeof(v.words));
        memcpy(v.words, &d->Buffer, view_bytes(*d));
        if constexpr (requires { d->Shader4ComponentMapping; }) v.mapping = d->Shader4ComponentMapping;
        if ((unsigned)d->ViewDimension == 1) {
            v.first = d->Buffer.FirstElement;
            v.elements = d->Buffer.NumElements;
            v.stride = d->Buffer.StructureByteStride;
            v.flags = d->Buffer.Flags;
        }
    } else if (r) {
        v.format = r->GetDesc().Format;
        v.dimension = ~0u; // implicit view derived by the runtime
    }
    AcquireSRWLockExclusive(&slots_lock);
    put(at, v);
    ++state().writes;
    ReleaseSRWLockExclusive(&slots_lock);
}
} // namespace
uint64_t stamp() {
    return serial.fetch_add(1, std::memory_order_relaxed) + 1;
}
void register_range(SIZE_T base, UINT count, UINT stride) {
    if (!base || !count || !stride)
        return;
    AcquireSRWLockExclusive(&slots_lock);
    auto& s = state();
    if (s.slots + count <= 8u * 1024 * 1024) {
        auto pos =
            std::lower_bound(s.ranges.begin(), s.ranges.end(), base, [](const Range& r, SIZE_T p) { return r.base < p; });
        s.ranges.insert(pos, {base, count, stride, std::make_unique<Slot[]>(count)});
        s.slots += count;
    } else
        ++s.replacements;
    ReleaseSRWLockExclusive(&slots_lock);
}
void stats() {
    AcquireSRWLockShared(&slots_lock);
    auto& s = state();
    xl::log("d3d12_xs DRED views: %llu writes, %llu copies, %zu host slots, %zu view payload high water, %llu cap misses, "
            "%llu resource identities",
            s.writes.load(), s.copied.load(), s.slots, s.payloads.size() - 1, s.replacements.load(), identities.load());
    ReleaseSRWLockShared(&slots_lock);
}
void write(host::D3D12_CPU_DESCRIPTOR_HANDLE at, host::ID3D12Resource* r, const host::D3D12_SHADER_RESOURCE_VIEW_DESC* d, uint64_t title_bytes_at, uint32_t twin) {
    save(at.ptr, r, d, 1, nullptr, title_bytes_at, twin);
}
void write(host::D3D12_CPU_DESCRIPTOR_HANDLE at, host::ID3D12Resource* r, const host::D3D12_UNORDERED_ACCESS_VIEW_DESC* d,
           host::ID3D12Resource* counter, uint64_t title_bytes_at, uint32_t twin) {
    save(at.ptr, r, d, 2, counter, title_bytes_at, twin);
}
void copy(UINT n, host::D3D12_CPU_DESCRIPTOR_HANDLE to, host::D3D12_CPU_DESCRIPTOR_HANDLE from, UINT step) {
    AcquireSRWLockExclusive(&slots_lock);
    for (UINT i = 0; i < n; ++i) {
        auto* dst = find_slot(to.ptr + SIZE_T(i) * step);
        const auto* src = find_slot(from.ptr + SIZE_T(i) * step);
        if (dst)
            assign(*dst, src ? src->payload : 0);
    }
    state().copied += n;
    ReleaseSRWLockExclusive(&slots_lock);
}
void copy_ranges(UINT nd, const host::D3D12_CPU_DESCRIPTOR_HANDLE* to, const UINT* dn, UINT ns,
                 const host::D3D12_CPU_DESCRIPTOR_HANDLE* from, const UINT* sn, UINT step) {
    UINT i = 0, j = 0, a = 0, b = 0;
    while (i < nd && j < ns) {
        UINT left = (dn ? dn[i] : 1) - a, right = (sn ? sn[j] : 1) - b;
        UINT n = (std::min)(left, right);
        if (n)
            copy(n, {to[i].ptr + SIZE_T(a) * step}, {from[j].ptr + SIZE_T(b) * step}, step);
        a += n;
        b += n;
        if (left == n) {
            ++i;
            a = 0;
        }
        if (right == n) {
            ++j;
            b = 0;
        }
    }
}
void forget_range(SIZE_T base, SIZE_T mirror) {
    AcquireSRWLockExclusive(&slots_lock);
    auto& s = state();
    for (auto i = s.ranges.begin(); i != s.ranges.end();) {
        if (i->base == base || (mirror && i->base == mirror)) {
            for (UINT k = 0; k < i->count; ++k)
                drop(i->slots[k].payload);
            s.slots -= i->count;
            i = s.ranges.erase(i);
        } else
            ++i;
    }
    ReleaseSRWLockExclusive(&slots_lock);
}
void forget(const DescriptorHeap* h) { forget_range(h->host_cpu, h->mirror_cpu); }
View read(SIZE_T at) {
    AcquireSRWLockShared(&slots_lock);
    View v = get(at);
    ReleaseSRWLockShared(&slots_lock);
    return v;
}
uint64_t destroyed_at(uint64_t id) {
    if (!id)
        return UINT64_MAX;
    const uint64_t history = state().deaths[id % capacity].load();
    if ((history >> 32) != id || (uint32_t)history == UINT32_MAX)
        return UINT64_MAX;
    return (uint32_t)history;
}
void print(const View& v, uint64_t submitted, uint64_t observed) {
    const uint64_t ended = destroyed_at(v);
    const bool tracked = ended != UINT64_MAX;
    const char* life = !v.kind              ? "unknown slot"
                       : !v.object          ? "null view"
                       : !tracked           ? "unknown lifetime"
                       : !ended             ? "alive"
                       : ended <= submitted ? "destroyed before submit"
                                            : "destroyed after submit";
    xl::log("d3d12_xs DRED view: %s revision %llu kind %u dim %u format %u object %p id %llu width %llu elements %llu+%u "
            "stride %u "
            "flags %#x component mapping %#x union %08x %08x %08x %08x %08x %08x %08x %08x end %llu sample %llu",
            life, v.version, v.kind, v.dimension, v.format, (void*)v.object, v.life, v.width, v.first, v.elements, v.stride,
            v.flags, v.mapping, v.words[0], v.words[1], v.words[2], v.words[3], v.words[4], v.words[5], v.words[6], v.words[7],
            tracked ? ended : 0, observed);
    if (v.twin)
        xl::log("d3d12_xs DRED view of a TWIN: title depth format %u, twin host format %u", v.twin & 0xFFFF, v.twin >> 16);
    if (v.counter)
        xl::log("d3d12_xs DRED UAV counter: host %p id %llu destruction sequence %llu (all ones = unknown)",
                (void*)v.counter, v.counter_life, destroyed_at(v.counter_life));
}
} // namespace xs::dred
