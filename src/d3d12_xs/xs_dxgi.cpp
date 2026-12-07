// d3d12_xs: the little DXGI a console title uses. There is no swap chain on the console; what remains is the path
// from the device to its output, which titles walk to name the display their frame interval follows:
//   device->QueryInterface(IDXGIDevice1) -> GetAdapter -> EnumOutputs(0) -> SetFrameIntervalX(output, ...)
// (the SDK's samples do exactly this in their DeviceResources). One object of each, alive for the process.
#include "xs_todo.h"

namespace xs {

static DXGIDevice2_Function_Table dxgi_device_table;
static DXGIAdapter2_Function_Table adapter_table;
static DXGIOutput_Function_Table output_table;
static IDXGIDevice2 g_dxgi_device;
static IDXGIAdapter2 g_adapter;
static IDXGIOutput g_output;

template <class... T> static bool one_of(REFIID iid) { return ((iid == __uuidof(T)) || ...); }

static HRESULT D3DAPI dxgi_query(IGraphicsUnknown* object, REFIID iid, void** out) {
    if (!out) {
        return E_POINTER;
    }
    IGraphicsUnknown* answer = nullptr;
    if (object == &g_dxgi_device) {
        if (one_of<IGraphicsUnknown, IDXGIObject, IDXGIDevice, IDXGIDevice1, IDXGIDevice2>(iid)) {
            answer = object;
        } else {
            return g_device.m_pFunction->QueryInterface(&g_device, iid, out);   // back to the Direct3D device
        }
    } else if (object == &g_adapter) {
        if (one_of<IGraphicsUnknown, IDXGIObject, IDXGIAdapter, IDXGIAdapter1, IDXGIAdapter2>(iid)) {
            answer = object;
        }
    } else if (one_of<IGraphicsUnknown, IDXGIObject, IDXGIOutput>(iid)) {
        answer = object;
    }
    if (!answer) {
        *out = nullptr;
        xl::log("d3d12_xs: QueryInterface on a DXGI object for {%08lx-%04x-...}: not answered", iid.Data1, iid.Data2);
        return E_NOINTERFACE;
    }
    answer->m_pFunction->AddRef(answer);
    *out = answer;
    return S_OK;
}
static ULONG D3DAPI dxgi_addref(IGraphicsUnknown* object) {
    return (ULONG)_InterlockedIncrement((volatile long*)&object->m_RefCount);
}
static ULONG D3DAPI dxgi_release(IGraphicsUnknown* object) {
    return (ULONG)_InterlockedDecrement((volatile long*)&object->m_RefCount);   // never destroyed
}

static HRESULT D3DAPI device_get_adapter(IDXGIDevice*, IDXGIAdapter** adapter) {
    g_adapter.m_pFunction->AddRef(&g_adapter);
    *adapter = &g_adapter;
    return S_OK;
}
static HRESULT D3DAPI device_get_parent(IDXGIObject*, REFIID iid, void** parent) {
    return dxgi_query(&g_adapter, iid, parent);
}
static HRESULT D3DAPI set_latency(IDXGIDevice1*, UINT) { return S_OK; }
static HRESULT D3DAPI get_latency(IDXGIDevice1*, UINT* latency) {
    *latency = 1;
    return S_OK;
}

static HRESULT D3DAPI adapter_outputs(IDXGIAdapter*, UINT index, IDXGIOutput** output) {
    if (index != 0) {
        *output = nullptr;
        return DXGI_ERROR_NOT_FOUND;
    }
    g_output.m_pFunction->AddRef(&g_output);
    *output = &g_output;
    return S_OK;
}
static HRESULT D3DAPI adapter_desc(IDXGIAdapter*, DXGI_ADAPTER_DESC* desc) {
    // The host's adapter under the console's struct (the same fields as the PC's).
    host::DXGI_ADAPTER_DESC1 d{};
    if (g_host.adapter) {
        g_host.adapter->GetDesc1(&d);
    }
    memset(desc, 0, sizeof *desc);
    memcpy(desc->Description, d.Description, sizeof desc->Description);
    desc->VendorId = d.VendorId;
    desc->DeviceId = d.DeviceId;
    desc->SubSysId = d.SubSysId;
    desc->Revision = d.Revision;
    desc->DedicatedVideoMemory = d.DedicatedVideoMemory;
    desc->SharedSystemMemory = d.SharedSystemMemory;
    desc->AdapterLuid = d.AdapterLuid;
    return S_OK;
}

static HRESULT D3DAPI output_desc(IDXGIOutput*, DXGI_OUTPUT_DESC* desc) {
    memset(desc, 0, sizeof *desc);
    lstrcpyW(desc->DeviceName, L"gulfstream");
    desc->DesktopCoordinates = {0, 0, 3840, 2160};
    desc->AttachedToDesktop = TRUE;
    return S_OK;
}
// The display's modes for the console's question "which refresh rates can I pace to": the title calls it twice,
// for the count and for the list. The SDK's own PC driver lists 3840 x 2160 at 60 and at 30 Hz; so do we, and 120 Hz
// with variable refresh in front when XL_DISPLAY_120=1.
static HRESULT D3DAPI output_modes_x(IDXGIOutput*, DXGI_FORMAT format, UINT, UINT* count, DXGIXBOX_MODE_DESC* modes) {
    if (!count) {
        return DXGI_ERROR_INVALID_CALL;
    }
    wchar_t value[8];
    const bool fast = GetEnvironmentVariableW(L"XL_DISPLAY_120", value, 8) && value[0] == L'1';
    const UINT rates[3] = {120, 60, 30};
    const UINT have = fast ? 3 : 2;
    if (modes) {
        if (*count < have) {
            return DXGI_ERROR_MORE_DATA;
        }
        for (UINT i = 0; i < have; i++) {
            const UINT rate = rates[i + (fast ? 0 : 1)];
            modes[i] = {};
            modes[i].Width = 3840;
            modes[i].Height = 2160;
            modes[i].RefreshRate = {rate, 1};
            modes[i].Format = format;
            modes[i].Flags = rate == 120 ? DXGIXBOX_MODE_FLAG_VARIABLE_REFRESH_RATE : DXGIXBOX_MODE_FLAG_NONE;
        }
    }
    *count = have;
    static std::atomic<long> said;
    if (said.fetch_add(1) < 2) {
        xl::log("d3d12_xs: GetDisplayModeListX(format %d): %u modes, 3840 x 2160 at %s60 and 30 Hz", (int)format, have,
                fast ? "120, " : "");
    }
    return S_OK;
}

static HRESULT D3DAPI output_vblank(IDXGIOutput*) {
    Sleep(1);   // TODO the host output's vertical blank
    return S_OK;
}

// Gives the device's DXGI side for an interface id, or null when the id is not DXGI's.
IGraphicsUnknown* dxgi_for(REFIID iid) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            XS_TODO_FILL(14, dxgi_device_table, DXGIDevice2_Function_Table);
            XS_TODO_FILL(15, adapter_table, DXGIAdapter2_Function_Table);
            XS_TODO_FILL(1, output_table, DXGIOutput_Function_Table);
            for (GraphicsUnknown_Function_Table* t :
                 {(GraphicsUnknown_Function_Table*)&dxgi_device_table, (GraphicsUnknown_Function_Table*)&adapter_table,
                  (GraphicsUnknown_Function_Table*)&output_table}) {
                t->QueryInterface = dxgi_query;
                t->AddRef = dxgi_addref;
                t->Release = dxgi_release;
                // IDXGIObject's four methods are not ID3D12Object's (which the common fill put there).
                DXGIObject_Function_Table* o = (DXGIObject_Function_Table*)t;
                o->SetPrivateData = [](IDXGIObject*, REFGUID, UINT, const void*) -> HRESULT { return S_OK; };
                o->SetPrivateDataInterface = [](IDXGIObject*, REFGUID, const IUnknown*) -> HRESULT { return S_OK; };
                o->GetPrivateData = [](IDXGIObject*, REFGUID, UINT* size, void*) -> HRESULT {
                    if (size) {
                        *size = 0;
                    }
                    return DXGI_ERROR_NOT_FOUND;
                };
                o->GetParent = [](IDXGIObject*, REFIID, void** parent) -> HRESULT {
                    *parent = nullptr;
                    return E_NOINTERFACE;
                };
            }
            DXGIDevice_Function_Table& d = dxgi_device_table.Device1Function.DeviceFunction;
            d.ObjectFunction.GetParent = device_get_parent;
            d.GetAdapter = device_get_adapter;
            dxgi_device_table.Device1Function.SetMaximumFrameLatency = set_latency;
            dxgi_device_table.Device1Function.GetMaximumFrameLatency = get_latency;
            DXGIAdapter_Function_Table& a = adapter_table.Adapter1Function.AdapterFunction;
            a.EnumOutputs = adapter_outputs;
            a.GetDesc = adapter_desc;
            output_table.GetDesc = output_desc;
            output_table.WaitForVBlank = output_vblank;
            output_table.GetDisplayModeListX = output_modes_x;
            object_init(&g_dxgi_device, &dxgi_device_table, K_Dxgi);
            object_init(&g_adapter, &adapter_table, K_Dxgi);
            object_init(&g_output, &output_table, K_Dxgi);
            return TRUE;
        },
        nullptr, nullptr);
    return one_of<IDXGIObject, IDXGIDevice, IDXGIDevice1, IDXGIDevice2>(iid) ? &g_dxgi_device : nullptr;
}

}  // namespace xs
