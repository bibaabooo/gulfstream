// xl_sdk_null.dll: a DIAGNOSTIC, not part of the layer's path. With `xlaunch --device sdk-null`
// (GULFSTREAM_DEVICE=sdk-null) the title's four calls into d3d12_xs.dll are led here (xlrt.dll replaces those four
// entries of the title's import table), and from here to the console vendor's own device library and user-mode
// driver in their PC builds, run in null-GPU mode. The question it answers: how far does the title get on the
// vendor's driver when nothing is rendered, and what does it ask of the other modules on the way.
//
// The launcher copies the SDK's files beside the title (the library as d3d12_xs_sdk.dll, since d3d12_xs.dll is
// ours). Two things are changed on the way:
//   - the create parameters get the documented debug flag "null GPU";
//   - the driver's memory requests go to xmem.dll's XMemAlloc/XMemFree, as on the console, where they reach the
//     allocator the title exports (__XMemAllocationHooks__). The title places e.g. its descriptor heaps through
//     that and stops when a heap is elsewhere. The PC build has a hook export for object memory
//     (GMemSetAllocationHooks) and takes graphics memory from two built-in routines that bypass it; those are led
//     to xmem.dll in the loaded copy, at the places this build of the driver has them, after a byte check.
#include "xl.h"
#include <d3d12_xs.h>

namespace {

void* (*g_alloc)(unsigned long long, unsigned long long);
void (*g_free)(void*, unsigned long long);
volatile long g_allocs, g_frees;
volatile LONG64 g_alloc_bytes;

// The driver's memory requests on their way to xmem.dll: counted; the first ones, and every large one or one
// below 4 GiB, are said with the fields of their attributes (object type = the driver's usage number, allocator,
// alignment as a power of two, memory type, 32-bit address): what the console's driver asks the title for.
void* counted_alloc(unsigned long long size, unsigned long long attributes) {
    void* at = g_alloc(size, attributes);
    _InterlockedExchangeAdd64(&g_alloc_bytes, LONG64(size));
    static volatile long large_said;
    bool large = (size >= 0x10000 || reinterpret_cast<ULONG_PTR>(at) < 0x100000000ull) && _InterlockedIncrement(&large_said) <= 256;
    if (_InterlockedIncrement(&g_allocs) <= 96 || !at || large) {
        xl::log("sdk-null: driver allocates %#llx bytes, attributes %#llx (object type %llu, page size %llu, allocator %llu, "
                "alignment 2^%llu, memory type %llu, 32-bit %llu) -> %p%s",
                size, attributes, attributes & 0x3fff, (attributes >> 14) & 3, (attributes >> 16) & 0xff, (attributes >> 24) & 0x1f,
                (attributes >> 29) & 0xf, (attributes >> 33) & 1, at, at ? "" : " FAILED");
    }
    return at;
}
void counted_free(void* at, unsigned long long attributes) {
    _InterlockedIncrement(&g_frees);
    g_free(at, attributes);
}

struct Library {
    HMODULE module = nullptr;
    HRESULT (*create)(IGraphicsUnknown*, const D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**) = nullptr;
    HRESULT (WINAPI* configure)(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION*) = nullptr;
    HRESULT (*serialize)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**) = nullptr;
    HRESULT (*deserializer)(LPCVOID, SIZE_T, REFIID, void**) = nullptr;
};

void bridge_memory() {
    HMODULE driver = LoadLibraryExW(L"xgs12_pc_xs.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    using AllocFn = void* (*)(unsigned long long, unsigned long long);
    using FreeFn = void (*)(void*, unsigned long long);
    auto set_hooks = driver ? reinterpret_cast<void (*)(AllocFn, FreeFn)>(GetProcAddress(driver, "GMemSetAllocationHooks")) : nullptr;
    g_alloc = xmem ? reinterpret_cast<AllocFn>(GetProcAddress(xmem, "XMemAlloc")) : nullptr;
    g_free = xmem ? reinterpret_cast<FreeFn>(GetProcAddress(xmem, "XMemFree")) : nullptr;
    if (!set_hooks || !g_alloc || !g_free) {
        xl::log("sdk-null: the driver's memory requests could NOT be led to xmem.dll (driver or export missing)");
        return;
    }
    set_hooks(counted_alloc, counted_free);
    struct Site { size_t rva; BYTE expect[12]; void* target; const char* name; };
    const Site sites[] = {
        {0xCC60, {0x40, 0x55, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xE9, 0x4C, 0x8B, 0xC2}, reinterpret_cast<void*>(&counted_alloc), "allocate"},
        {0xCD90, {0x48, 0xB8, 0x00, 0x00, 0x00, 0xE0, 0x01, 0x00, 0x00, 0x00, 0x48, 0x85}, reinterpret_cast<void*>(&counted_free), "free"},
    };
    for (const Site& site : sites) {
        BYTE* at = reinterpret_cast<BYTE*>(driver) + site.rva;
        bool same = memcmp(at, site.expect, sizeof site.expect) == 0;
        DWORD old = 0;
        if (same && VirtualProtect(at, 12, PAGE_EXECUTE_READWRITE, &old)) {
            BYTE jump[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};  // mov rax, target; jmp rax
            memcpy(jump + 2, &site.target, 8);
            memcpy(at, jump, sizeof jump);
            VirtualProtect(at, 12, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 12);
        }
        xl::log("sdk-null: the driver's built-in '%s' routine %s", site.name,
                same ? "is led to xmem.dll" : "is NOT the build this was written against: left alone");
    }
}

// First called while the process is still single-threaded (the title's D3D12ConfigureVirtualMemoryX).
Library* library() {
    static Library lib;
    static bool tried = false, usable = false;
    if (!tried) {
        tried = true;
        lib.module = LoadLibraryExW(L"d3d12_xs_sdk.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (lib.module) {
            lib.create = reinterpret_cast<decltype(lib.create)>(GetProcAddress(lib.module, "D3D12XboxCreateDevice"));
            lib.configure = reinterpret_cast<decltype(lib.configure)>(GetProcAddress(lib.module, "D3D12ConfigureVirtualMemoryX"));
            lib.serialize = reinterpret_cast<decltype(lib.serialize)>(GetProcAddress(lib.module, "D3D12SerializeVersionedRootSignature"));
            lib.deserializer = reinterpret_cast<decltype(lib.deserializer)>(GetProcAddress(lib.module, "D3D12CreateRootSignatureDeserializer"));
        }
        usable = lib.create && lib.configure && lib.serialize && lib.deserializer;
        xl::log("sdk-null: the SDK's device library %s", usable ? "is loaded, the title's device calls go to it" : "is NOT usable");
        if (usable) bridge_memory();
    }
    return usable ? &lib : nullptr;
}

}  // namespace

extern "C" {

__declspec(dllexport) HRESULT XlSdkNull_CreateDevice(IGraphicsUnknown* adapter, const D3D12XBOX_CREATE_DEVICE_PARAMETERS* p, REFIID iid,
                                                     void** device) {
    Library* lib = library();
    if (!lib || !p) return E_FAIL;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS changed = *p;
    changed.ProcessDebugFlags |= D3D12XBOX_PROCESS_DEBUG_FLAG_NULL_GPU;
    HRESULT hr = lib->create(adapter, &changed, iid, device);
    xl::log("sdk-null: D3D12XboxCreateDevice by the SDK's driver, null GPU (version %u, debug flags %#x -> %#x, command ring %#x, "
            "create flags %#x) -> %#lx, device %p",
            p->Version, unsigned(p->ProcessDebugFlags), unsigned(changed.ProcessDebugFlags), p->GraphicsCommandQueueRingSizeBytes,
            unsigned(p->CreateDeviceFlags), hr, device ? *device : nullptr);
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XlSdkNull_ConfigureVirtualMemory(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION* configuration) {
    Library* lib = library();
    HRESULT hr = lib ? lib->configure(configuration) : E_FAIL;
    xl::log("sdk-null: D3D12ConfigureVirtualMemoryX by the SDK's library -> %#lx", hr);
    return hr;
}

__declspec(dllexport) HRESULT XlSdkNull_SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob,
                                                                        ID3DBlob** errors) {
    Library* lib = library();
    return lib ? lib->serialize(desc, blob, errors) : E_FAIL;
}

__declspec(dllexport) HRESULT XlSdkNull_CreateRootSignatureDeserializer(LPCVOID data, SIZE_T size, REFIID iid, void** out) {
    Library* lib = library();
    return lib ? lib->deserializer(data, size, iid, out) : E_FAIL;
}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH && g_allocs) {
        xl::log("sdk-null: the driver made %ld allocations (%lld MiB asked in all) and %ld frees through xmem.dll", g_allocs,
                g_alloc_bytes >> 20, g_frees);
    }
    return TRUE;
}
