// d3d12_xs: both worlds in one translation unit.
//
// The console's Direct3D 12 header and the host's cannot be mixed as they are: both name their types ID3D12Device,
// D3D12_RESOURCE_DESC, DXGI_FORMAT. Here the HOST's headers (Agility SDK, DXGI) are included inside `namespace host`
// and the console's header after them at global scope, so that a table function of ours sees both and calls the host
// directly: console call -> one function of ours -> one host call, no second hop through a C interface.
#pragma once
#include <windows.h>
#include <ole2.h>
#include <unknwn.h>
#include <oaidl.h>
#include <ocidl.h>
#include <rpc.h>
#include <rpcndr.h>
#include <emmintrin.h>

#pragma warning(push)
#pragma warning(disable : 4005)  // the two headers define many of the same constants

// Entry points both headers declare with C linkage and different parameter types: the host's get another name here
// (they are reached with GetProcAddress, see xs_host.cpp, because our own module exports the same names).
#define D3D12CreateDevice host_D3D12CreateDevice
#define D3D12GetDebugInterface host_D3D12GetDebugInterface
#define D3D12EnableExperimentalFeatures host_D3D12EnableExperimentalFeatures
#define D3D12SerializeRootSignature host_D3D12SerializeRootSignature
#define D3D12CreateRootSignatureDeserializer host_D3D12CreateRootSignatureDeserializer
#define D3D12SerializeVersionedRootSignature host_D3D12SerializeVersionedRootSignature
#define D3D12CreateVersionedRootSignatureDeserializer host_D3D12CreateVersionedRootSignatureDeserializer
#define D3D12GetInterface host_D3D12GetInterface
namespace host {
#include <d3dcommon.h>
#include <dxgiformat.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
// Constants both headers define as macros with different values: the host's are kept under names of their own.
enum : unsigned { SDK_VERSION = D3D12_SDK_VERSION };
}  // namespace host
#undef D3D12CreateDevice
#undef D3D12GetDebugInterface
#undef D3D12EnableExperimentalFeatures
#undef D3D12SerializeRootSignature
#undef D3D12CreateRootSignatureDeserializer
#undef D3D12SerializeVersionedRootSignature
#undef D3D12CreateVersionedRootSignatureDeserializer
#undef D3D12GetInterface

// Guards the host's headers set and the console's header tests before defining its own types.
#undef __dxgicommon_h__
#undef __dxgitype_h__
#undef __dxgiformat_h__
#undef __dxgit_h__
#undef __dxgit1_2_h__
#undef DXGI_FORMAT_DEFINED
#undef D3DCOLORVALUE_DEFINED
#undef __DXGI_SAMPLE_DESC__DEFINED__
#undef __D3D11_RECT__DEFINED__
#undef _D3D10_CONSTANTS
#undef _D3D10_1_CONSTANTS
#undef _D3D11_CONSTANTS
#undef _D3D11_1_CONSTANTS
#undef _D3D11_2_CONSTANTS
#undef __D3D_PRIMITIVE_TOPOLOGY__DEFINED__
#undef __D3D_PRIMITIVE__DEFINED__
#undef __D3D_SRV_DIMENSION__DEFINED__
#undef __D3D_NAME__DEFINED__
#undef __D3D_REGISTER_COMPONENT_TYPE__DEFINED__
#undef _D3D12_CONSTANTS

// RULE: host interface ids are always written __uuidof(host::X). The IID_ symbols name the CONSOLE's ids here (the
// two headers declare the same C symbols, and a few console interfaces have ids of their own).
//
// The console's interface ids are DATA our module exports (the SDK's import library lists them), so they are
// defined here, once per translation unit and folded by the linker.
#ifndef INITGUID
#define INITGUID
#endif
#include <initguid.h>
#define __NO_XBOX_GRAPHICS_MISMATCH__
#include <d3d12_xs.h>
#pragma warning(pop)
