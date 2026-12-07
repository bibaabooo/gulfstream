// xshader: the host root signature that goes with translated shaders, derived mechanically from the title's.
//
// THE RULE (README.md, "Binding"). A translated shader declares each resource where its descriptor comes from
// in the TITLE's root signature, not at the title's HLSL register:
//
//   root parameter i, descriptor table:  descriptor number k of the table  ->  register k, space 100 + i
//                                        (k = OffsetInDescriptorsFromTableStart of its range + index in range;
//                                         t/u/s by the range's type; a CBV range is an SRV range: constant
//                                         buffers of tables are read raw, README.md section 0)
//   root parameter i, root CBV/SRV/UAV:  register 0 (b0 / t0 / u0), space 100 + i
//   root parameter i, root constants:    cbuffer at b0, space 100 + i, the 32-bit values in order
//   static sampler n (pStaticSamplers[n]): register s<n>, space 99
//   descriptor heaps (SM 6.6 dynamic resources): ResourceDescriptorHeap[i] / SamplerDescriptorHeap[i] with the
//                                        title's index i (resources 32 bytes, samplers 16 bytes apart on the console)
//
// So the host signature has the same parameters in the same order with the same types, counts and table
// layout; only register and space of every range and descriptor change. Root ARGUMENTS (tables, addresses,
// constants) are therefore passed through unchanged, and a translation depends on the shader alone (its
// hash), not on registers or spaces, which the stripped title containers do not even carry.
//
// Header-only; needs <d3d12.h>. The native code names a static sampler by its number in the root signature (the
// root layout's "immediate sampler" entry carries it), not by register and space, hence register = that number.
#pragma once
#include <d3d12.h>

#include <vector>

namespace xs {

constexpr UINT kHostRootSpace = 100;
constexpr UINT kHostStaticSamplerSpace = 99;

struct HostRootSignature {
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges;  // one vector per table parameter (empty otherwise)
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    // number of descriptors each table needs (0 for other parameters; unbounded ranges count as 1)
    std::vector<UINT> table_size;
};

inline void derive_host_root_signature(const D3D12_ROOT_SIGNATURE_DESC1& title, HostRootSignature& out) {
    out.samplers.assign(title.pStaticSamplers, title.pStaticSamplers + title.NumStaticSamplers);
    for (UINT n = 0; n < title.NumStaticSamplers; n++) {
        out.samplers[n].ShaderRegister = n;
        out.samplers[n].RegisterSpace = kHostStaticSamplerSpace;
    }
    out.ranges.assign(title.NumParameters, {});
    out.params.assign(title.pParameters, title.pParameters + title.NumParameters);
    out.table_size.assign(title.NumParameters, 0);
    for (UINT i = 0; i < title.NumParameters; i++) {
        D3D12_ROOT_PARAMETER1& p = out.params[i];
        const UINT space = kHostRootSpace + i;
        switch (p.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                auto& r = out.ranges[i];
                r.assign(p.DescriptorTable.pDescriptorRanges, p.DescriptorTable.pDescriptorRanges + p.DescriptorTable.NumDescriptorRanges);
                UINT next = 0;  // where an appended range starts
                for (auto& range : r) {
                    UINT offset = range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                                      ? next
                                      : range.OffsetInDescriptorsFromTableStart;
                    range.OffsetInDescriptorsFromTableStart = offset;
                    range.BaseShaderRegister = offset;
                    // translated programs read a table's constant buffers as raw buffers (t<k>): the entries must
                    // hold raw SRVs of the same bytes (any 16-byte start; a CBV would need 256)
                    if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    range.RegisterSpace = space;
                    UINT count = range.NumDescriptors == UINT_MAX ? 1 : range.NumDescriptors;
                    next = offset + count;
                    if (next > out.table_size[i]) out.table_size[i] = next;
                }
                p.DescriptorTable.pDescriptorRanges = r.data();
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                p.Constants.ShaderRegister = 0;
                p.Constants.RegisterSpace = space;
                break;
            default:  // root CBV, SRV, UAV
                p.Descriptor.ShaderRegister = 0;
                p.Descriptor.RegisterSpace = space;
                break;
        }
    }
    out.desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    out.desc.Desc_1_1 = title;
    out.desc.Desc_1_1.pParameters = out.params.data();
    out.desc.Desc_1_1.pStaticSamplers = out.samplers.data();
}

// Channel class (translator 60; xshader.h kUintTwinSpace): the uint4 twin of a table's SRV range, the same entries at
// the same registers in space kHostUintTwinSpace + parameter. Ranges of one type may overlap in a table (D3D12 root
// signature rules: only ranges of different types may not), so this costs no root dword and no descriptor.
constexpr UINT kHostUintTwinSpace = 200;
constexpr UINT kHostChannelClassSpace = 95;
inline D3D12_DESCRIPTOR_RANGE1 uint_twin_range(const D3D12_DESCRIPTOR_RANGE1& srv, UINT parameter) {
    D3D12_DESCRIPTOR_RANGE1 r = srv;
    r.RegisterSpace = kHostUintTwinSpace + parameter;
    return r;
}
// Adds the twins of typed view ranges (rule-derived signature: ranges at their resolved offsets).
inline void add_uint_twins(HostRootSignature& out) {
    for (UINT i = 0; i < (UINT)out.params.size() && i < (UINT)out.ranges.size(); i++) {
        auto& p = out.params[i];
        if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        auto& r = out.ranges[i];
        const size_t n = r.size();
        for (size_t k = 0; k < n; k++)
            if (r[k].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || r[k].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
                r.push_back(uint_twin_range(r[k], i));
        p.DescriptorTable.pDescriptorRanges = r.data();
        p.DescriptorTable.NumDescriptorRanges = (UINT)r.size();
    }
}
// The channel-class constant: one root dword (b0, space kHostChannelClassSpace) after the existing parameters, or
// 0xff when the signature has no dword left (programs with channel classes are then refused under it, by name).
inline uint8_t append_channel_class(HostRootSignature& out) {
    UINT cost = 0;
    for (const auto& p : out.params)
        cost += p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1 :
                p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 2;
    if (cost > 63 || out.params.size() >= 64 || (out.desc.Desc_1_1.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE))
        return 0xff;
    const auto at = (uint8_t)out.params.size();
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants = {0, kHostChannelClassSpace, 1};
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    out.params.push_back(p);
    out.desc.Desc_1_1.pParameters = out.params.data();
    out.desc.Desc_1_1.NumParameters = (UINT)out.params.size();
    return at;
}

// Private raw window. Existing parameters keep their numbers. The shared signature can
// still serve ordinary shaders when all 64 root dwords are already spoken for.
inline uint8_t append_global_window(HostRootSignature& out) {
    UINT cost = 0;
    for (const auto& p : out.params)
        cost += p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1 :
                p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 2;
    if (cost > 63 || (out.desc.Desc_1_1.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) return 0xff;
    const auto first = (uint8_t)out.params.size();
    D3D12_ROOT_PARAMETER1 buffer{};
    // Descriptor zero is the fast contiguous pool. The directory and the raw
    // views of physical homes share the same table and retain title heap indices.
    static const D3D12_DESCRIPTOR_RANGE1 ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 96, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 96, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1},
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 96, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 2},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 1, 96, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 3}
    };
    buffer.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    buffer.DescriptorTable = {4, ranges};
    out.params.push_back(buffer);
    out.desc.Desc_1_1.pParameters = out.params.data();
    out.desc.Desc_1_1.NumParameters = (UINT)out.params.size();
    return first;
}

// Root views past their run (translator 132, xshader.h kRootFarSpace, README.md "Root views past their run (132)"): per
// root SRV parameter i of the title (the first ranges.size() parameters are the title's), three root constants (title
// address low, high, room) at register b<i>, space kHostRootFarSpace, visible to every stage, appended after every other
// parameter (the title's, the sampler table, the window and the channel class keep their numbers). far_param[i] is the
// host parameter, 0xff for a parameter that is no root SRV or for which no 3 root dwords or no parameter were left (a
// program that routes that view is then refused under the signature, by name). Keyed by the title's parameter number,
// so a translation does not depend on the signature. Returns how many were appended.
constexpr UINT kHostRootFarSpace = 94;
inline unsigned append_root_far(HostRootSignature& out, uint8_t far_param[64]) {
    for (unsigned i = 0; i < 64; i++) far_param[i] = 0xff;
    if (out.desc.Desc_1_1.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) return 0;
    UINT cost = 0;
    for (const auto& p : out.params)
        cost += p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1 :
                p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 2;
    const UINT title = (UINT)out.ranges.size() < 64 ? (UINT)out.ranges.size() : 64;
    unsigned added = 0;
    for (UINT i = 0; i < title && i < out.params.size(); i++) {
        if (out.params[i].ParameterType != D3D12_ROOT_PARAMETER_TYPE_SRV) continue;
        if (cost + 3 > 64 || out.params.size() >= 64) continue;
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {i, kHostRootFarSpace, 3};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        far_param[i] = (uint8_t)out.params.size();
        out.params.push_back(p);
        cost += 3;
        ++added;
    }
    out.desc.Desc_1_1.pParameters = out.params.data();
    out.desc.Desc_1_1.NumParameters = (UINT)out.params.size();
    return added;
}

// A static sampler of the host root signature from the console's 4-dword hardware sampler (SQ_IMG_SAMP_WORD0..3: the
// words a program builds for an immediate sampler, Binding::sampler_words), for bindings in kHostImmediateSamplerSpace.
// `comparison`: the program samples with a comparison (Binding::compare). Fields as in the public register
// descriptions of this GPU family (checked against the words the console compiler builds for known samplers).
constexpr UINT kHostImmediateSamplerSpace = 98;
inline D3D12_STATIC_SAMPLER_DESC static_sampler_from_words(const uint32_t w[4], UINT shader_register, bool comparison) {
    D3D12_STATIC_SAMPLER_DESC d{};
    static const D3D12_TEXTURE_ADDRESS_MODE clamp[8] = {
        D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
    d.AddressU = clamp[w[0] & 7], d.AddressV = clamp[w[0] >> 3 & 7], d.AddressW = clamp[w[0] >> 6 & 7];
    d.MaxAnisotropy = 1u << (w[0] >> 9 & 7);
    if (d.MaxAnisotropy > 16) d.MaxAnisotropy = 16;
    d.ComparisonFunc = (D3D12_COMPARISON_FUNC)((w[0] >> 12 & 7) + 1);
    uint32_t mode = w[0] >> 29 & 3;  // 0 blend, 1 minimum, 2 maximum
    d.MinLOD = (float)(w[1] & 0xfff) / 256.0f, d.MaxLOD = (float)(w[1] >> 12 & 0xfff) / 256.0f;
    if ((w[1] >> 12 & 0xfff) == 0xfff) d.MaxLOD = D3D12_FLOAT32_MAX;
    int32_t bias = (int32_t)(w[2] << 18) >> 18;  // s5.8
    d.MipLODBias = (float)bias / 256.0f;
    uint32_t mag = w[2] >> 20 & 3, min = w[2] >> 22 & 3, mip = w[2] >> 26 & 3;
    bool aniso = mag >= 2 || min >= 2;
    D3D12_FILTER_TYPE fmin = min & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, fmag = mag & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = mip == 2 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_REDUCTION_TYPE red = comparison ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON
                                      : mode == 1 ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM
                                      : mode == 2 ? D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
                                                  : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    d.Filter = aniso ? D3D12_ENCODE_ANISOTROPIC_FILTER(red) : D3D12_ENCODE_BASIC_FILTER(fmin, fmag, fmip, red);
    if (mip == 0) d.MaxLOD = d.MinLOD;  // no mip filter: the base level only
    uint32_t border = w[3] >> 30 & 3;
    d.BorderColor = border == 1 ? D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK : border == 2 ? D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE : D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    d.ShaderRegister = shader_register, d.RegisterSpace = kHostImmediateSamplerSpace;
    d.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return d;
}

inline D3D12_SAMPLER_DESC dynamic_sampler_from_words(const uint32_t w[4], bool comparison) {
    const auto s = static_sampler_from_words(w, 0, comparison);
    D3D12_SAMPLER_DESC d{};
    d.Filter = s.Filter;
    d.AddressU = s.AddressU, d.AddressV = s.AddressV, d.AddressW = s.AddressW;
    d.MipLODBias = s.MipLODBias;
    d.MaxAnisotropy = s.MaxAnisotropy;
    d.ComparisonFunc = comparison ? s.ComparisonFunc : D3D12_COMPARISON_FUNC_NEVER;
    const bool border = s.AddressU == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
                        s.AddressV == D3D12_TEXTURE_ADDRESS_MODE_BORDER || s.AddressW == D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    const float a = border && s.BorderColor != D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK ? 1.0f : 0.0f;
    const float c = border && s.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE ? 1.0f : 0.0f;
    d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = c;
    d.BorderColor[3] = a;
    d.MinLOD = s.MinLOD, d.MaxLOD = s.MaxLOD;
    return d;
}

}  // namespace xs
