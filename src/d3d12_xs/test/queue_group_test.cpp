// Verify the arguments passed at the host API boundary. The control models the default creator
// used by CreateCommandQueue. This test never submits GPU work.
#include "xs_queue_group.h"
#include <cstdio>

struct QueueCall {
    GUID creator{};
    host::D3D12_COMMAND_QUEUE_DESC desc{};
    HRESULT result = S_OK;

    HRESULT CreateCommandQueue1(const host::D3D12_COMMAND_QUEUE_DESC* d, REFGUID id, REFIID, void**) {
        desc = *d;
        creator = id;
        return result;
    }
    HRESULT CreateCommandQueue(const host::D3D12_COMMAND_QUEUE_DESC* d, REFIID iid, void** out) {
        return CreateCommandQueue1(d, GUID{}, iid, out);
    }
};

int main() {
    const host::D3D12_COMMAND_LIST_TYPE types[] = {host::D3D12_COMMAND_LIST_TYPE_DIRECT, host::D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                   host::D3D12_COMMAND_LIST_TYPE_COMPUTE, host::D3D12_COMMAND_LIST_TYPE_COPY};
    QueueCall calls[4]{};
    host::ID3D12CommandQueue* queue = nullptr;
    for (UINT i = 0; i < 4; ++i) {
        const host::D3D12_COMMAND_QUEUE_DESC d{types[i], host::D3D12_COMMAND_QUEUE_PRIORITY_HIGH, host::D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        if (FAILED(xs::create_title_queue(&calls[i], d, i + 1, &queue)) || memcmp(&d, &calls[i].desc, sizeof d)) return 1;
    }
    auto independent = [](const GUID& a, const GUID& b) { return !IsEqualGUID(a, b); };
    const GUID shared{};
    for (UINT i = 0; i < 3; ++i) {
        if (!independent(calls[i].creator, shared)) return 2;
        for (UINT j = 0; j < i; ++j) {
            if (!independent(calls[i].creator, calls[j].creator)) return 3;
        }
    }
    if (independent(calls[3].creator, shared)) return 4;
    QueueCall oldDirect, oldCompute;
    oldDirect.CreateCommandQueue(&calls[0].desc, __uuidof(host::ID3D12CommandQueue), (void**)&queue);
    oldCompute.CreateCommandQueue(&calls[1].desc, __uuidof(host::ID3D12CommandQueue), (void**)&queue);
    if (independent(oldDirect.creator, oldCompute.creator)) return 5;
    QueueCall failed;
    failed.result = E_OUTOFMEMORY;
    if (xs::create_title_queue(&failed, calls[1].desc, 5, &queue) != E_OUTOFMEMORY) return 6;
    puts("queue groups: three independent creators, copy default, shared-creator control detected, failure propagated");
    return 0;
}
