#pragma once
#include "xs_headers.h"

namespace xs {

// Windows may group DIRECT and COMPUTE queues with the same creator ID. Each title queue
// has its own fence timeline. Give the direct and compute queues independent scheduling groups.
// The serial also distinguishes successive queues created for the same console pipe and slot.
template<class Device>
HRESULT create_title_queue(Device* device, const host::D3D12_COMMAND_QUEUE_DESC& desc,
                           UINT serial, host::ID3D12CommandQueue** out) {
    const GUID creator = {serial, 0x22f9, 0x43af, {0x8e, 0x3c, 0x57, 0x7a, 0x71, 0xe5, 0xd4, 0xa1}};
    if (desc.Type == host::D3D12_COMMAND_LIST_TYPE_COPY) {
        return device->CreateCommandQueue(&desc, __uuidof(host::ID3D12CommandQueue), (void**)out);
    }
    return device->CreateCommandQueue1(&desc, creator, __uuidof(host::ID3D12CommandQueue), (void**)out);
}

}  // namespace xs
