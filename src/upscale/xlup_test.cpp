// xlup_test: standalone D3D12 test harness for xlup (NVIDIA Streamline manual hooking).
//
// Renders a jittered 3D scene (rotating colored cubes on a procedural checkered grid floor + sky)
// at DLSS render resolution with exact camera+object motion vectors and reversed-Z depth, upscales
// via DLSS Super Resolution to output resolution, tonemaps to HUD-less RGBA8, tags resources for
// DLSS Frame Generation, and presents via xlup_present().
//
// Shaders are embedded HLSL text compiled at runtime via dxcompiler.dll (no hand-written bytecode).
//
// Usage:
//   xlup_test [--seconds N] [--quality perf|balanced|quality|dlaa|off]
//             [--fg on|off] [--reflex on|boost|off] [--capture <folder>]
//             [--width W] [--height H] [--sl-dir <folder>] [--no-verify]

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dxcapi.h>

#include "xlup.h"

// Export Agility SDK 1.620.2 parameters so D3D12 loads .\D3D12\D3D12Core.dll beside xlup_test.exe.
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 620;
__declspec(dllexport) extern const char* D3D12SDKPath   = ".\\D3D12\\";
}

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kBackBuffers    = 3;
constexpr uint32_t kFramesInFlight = 2;
constexpr uint32_t kNumCubes       = 4;
constexpr uint32_t kDrawsPerFrame  = 1 + 1 + kNumCubes;  // sky + floor + 4 cubes
constexpr uint32_t kCbSliceBytes   = 512;                // >= sizeof(DrawCB), 256-byte aligned

// -------------------------------------------------------------------------------------------------
// Embedded HLSL shaders (compiled at runtime with dxcompiler.dll, Shader Model 6.0)
// -------------------------------------------------------------------------------------------------

static const char* kSceneHlsl = R"HLSL(
cbuffer DrawCB : register(b0) {
    row_major float4x4 g_model;
    row_major float4x4 g_prev_model;
    row_major float4x4 g_curr_vp_jittered;
    row_major float4x4 g_curr_vp_unjittered;
    row_major float4x4 g_prev_vp_unjittered;
    row_major float4x4 g_clip_to_prev_clip;
    float4             g_base_color;   // w > 0.5 => procedural grid floor
};

struct VSIn {
    float3 pos : POSITION;
    float3 nrm : NORMAL;
};

struct VSOut {
    float4 pos       : SV_Position;
    float3 world_pos : TEXCOORD0;
    float3 world_nrm : TEXCOORD1;
    float4 curr_clip : TEXCOORD2;
    float4 prev_clip : TEXCOORD3;
};

struct PSOut {
    float4 color : SV_Target0;
    float2 mvec  : SV_Target1;
};

VSOut scene_vs(VSIn i) {
    VSOut o;
    float4 wp      = mul(float4(i.pos, 1.0f), g_model);
    float4 prev_wp = mul(float4(i.pos, 1.0f), g_prev_model);
    o.pos          = mul(wp, g_curr_vp_jittered);
    o.curr_clip    = mul(wp, g_curr_vp_unjittered);
    o.prev_clip    = mul(prev_wp, g_prev_vp_unjittered);
    o.world_pos    = wp.xyz;
    o.world_nrm    = normalize(mul(float4(i.nrm, 0.0f), g_model).xyz);
    return o;
}

float2 compute_mv_uv(float4 curr_clip, float4 prev_clip) {
    float2 curr_ndc = curr_clip.xy / curr_clip.w;
    float2 prev_ndc = prev_clip.xy / prev_clip.w;
    float2 curr_uv  = float2(curr_ndc.x * 0.5f + 0.5f, 0.5f - curr_ndc.y * 0.5f);
    float2 prev_uv  = float2(prev_ndc.x * 0.5f + 0.5f, 0.5f - prev_ndc.y * 0.5f);
    return prev_uv - curr_uv;
}

PSOut scene_ps(VSOut i) {
    float3 N = normalize(i.world_nrm);
    float3 L = normalize(float3(0.45f, 0.80f, -0.35f));
    float  ndotl = saturate(dot(N, L));

    float3 albedo = g_base_color.rgb;
    if (g_base_color.w > 0.5f) {
        // Procedural anti-aliased grid + checkerboard on the ground plane (y == 0).
        float2 p    = i.world_pos.xz;
        float2 cell = floor(p);
        float  chk  = fmod(abs(cell.x + cell.y), 2.0f);
        float2 frac_p = abs(frac(p - 0.5f) - 0.5f);
        float2 fw     = max(fwidth(p), float2(1e-4f, 1e-4f));
        float2 line_a = smoothstep(fw * 1.5f, fw * 0.5f, frac_p);
        float  grid   = max(line_a.x, line_a.y);
        float3 base   = lerp(float3(0.14f, 0.16f, 0.20f), float3(0.24f, 0.27f, 0.32f), chk);
        albedo        = lerp(base, float3(0.75f, 0.82f, 0.92f), grid * 0.75f);
    }

    float3 sky_amb = lerp(float3(0.10f, 0.12f, 0.16f), float3(0.28f, 0.34f, 0.44f), N.y * 0.5f + 0.5f);
    float3 lit     = albedo * (sky_amb + float3(1.15f, 1.10f, 1.00f) * ndotl);

    PSOut o;
    o.color = float4(lit, 1.0f);
    o.mvec  = compute_mv_uv(i.curr_clip, i.prev_clip);
    return o;
}

struct SkyVSOut {
    float4 pos : SV_Position;
    float2 ndc : TEXCOORD0;
};

SkyVSOut sky_vs(uint vid : SV_VertexID) {
    float2 uv  = float2((vid << 1) & 2, vid & 2);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    SkyVSOut o;
    // Far plane in reversed-Z is depth == 0.0f.
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.ndc = ndc;
    return o;
}

PSOut sky_ps(SkyVSOut i) {
    float t = saturate(i.ndc.y * 0.5f + 0.5f);
    float3 col = lerp(float3(0.16f, 0.22f, 0.34f), float3(0.04f, 0.08f, 0.18f), t);

    // Exact camera motion vector for sky background at far plane (reversed-Z depth == 0).
    float4 curr_clip = float4(i.ndc.x, i.ndc.y, 0.0f, 1.0f);
    float4 prev_clip = mul(curr_clip, g_clip_to_prev_clip);

    PSOut o;
    o.color = float4(col, 1.0f);
    o.mvec  = compute_mv_uv(curr_clip, prev_clip);
    return o;
}
)HLSL";

static const char* kBlitHlsl = R"HLSL(
Texture2D<float4> g_src : register(t0);
SamplerState      g_smp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut blit_vs(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1) & 2, vid & 2);
    VSOut o;
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    o.uv  = uv;
    return o;
}

float3 tonemap_aces(float3 x) {
    const float a = 2.51f;
    const float b = 0.03f;
    const float c = 2.43f;
    const float d = 0.59f;
    const float e = 0.14f;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float4 blit_ps(VSOut i) : SV_Target0 {
    float3 hdr  = max(g_src.Sample(g_smp, i.uv).rgb, 0.0f);
    float3 tm   = tonemap_aces(hdr);
    float3 srgb = pow(tm, 1.0f / 2.2f);
    return float4(srgb, 1.0f);
}
)HLSL";

// -------------------------------------------------------------------------------------------------
// Minimal row-major 3D math (DirectX row-vector convention: v_out = v_in * M, left-handed)
// -------------------------------------------------------------------------------------------------

struct Vec3 {
    float x, y, z;
};

struct Mat4 {
    float m[16];  // row-major: element (r, c) is m[r * 4 + c]
};

Vec3 v_sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 v_cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float v_dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 v_norm(Vec3 v) {
    float len = std::sqrt(v_dot(v, v));
    return (len > 1e-8f) ? Vec3{v.x / len, v.y / len, v.z / len} : Vec3{0.0f, 0.0f, 1.0f};
}

Mat4 mat_identity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

Mat4 mat_mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            r.m[row * 4 + col] =
                a.m[row * 4 + 0] * b.m[0 * 4 + col] +
                a.m[row * 4 + 1] * b.m[1 * 4 + col] +
                a.m[row * 4 + 2] * b.m[2 * 4 + col] +
                a.m[row * 4 + 3] * b.m[3 * 4 + col];
        }
    }
    return r;
}

Mat4 mat_invert(const Mat4& in) {
    const float* m = in.m;
    float inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];

    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    Mat4 r{};
    if (std::fabs(det) > 1e-12f) {
        float inv_det = 1.0f / det;
        for (int i = 0; i < 16; ++i) r.m[i] = inv[i] * inv_det;
    }
    return r;
}

// Left-handed look-at view matrix (row-vector convention), returning orthonormal basis vectors too.
Mat4 mat_look_at_lh(Vec3 eye, Vec3 target, Vec3 world_up, Vec3& out_right, Vec3& out_up, Vec3& out_fwd) {
    out_fwd   = v_norm(v_sub(target, eye));
    out_right = v_norm(v_cross(world_up, out_fwd));
    out_up    = v_cross(out_fwd, out_right);

    Mat4 r{};
    r.m[0]  = out_right.x; r.m[1]  = out_up.x; r.m[2]  = out_fwd.x; r.m[3]  = 0.0f;
    r.m[4]  = out_right.y; r.m[5]  = out_up.y; r.m[6]  = out_fwd.y; r.m[7]  = 0.0f;
    r.m[8]  = out_right.z; r.m[9]  = out_up.z; r.m[10] = out_fwd.z; r.m[11] = 0.0f;
    r.m[12] = -v_dot(out_right, eye);
    r.m[13] = -v_dot(out_up, eye);
    r.m[14] = -v_dot(out_fwd, eye);
    r.m[15] = 1.0f;
    return r;
}

// Left-handed reversed-Z perspective projection (near -> z_ndc = 1.0, far -> z_ndc = 0.0).
Mat4 mat_perspective_lh_reversed_z(float fov_y_rad, float aspect, float near_z, float far_z) {
    const float sy = 1.0f / std::tan(fov_y_rad * 0.5f);
    const float sx = sy / aspect;
    Mat4 r{};
    r.m[0]  = sx;
    r.m[5]  = sy;
    r.m[10] = -near_z / (far_z - near_z);
    r.m[11] = 1.0f;
    r.m[14] = (far_z * near_z) / (far_z - near_z);
    r.m[15] = 0.0f;
    return r;
}

Mat4 mat_trs(Vec3 pos, float rot_y, float rot_x, float scale) {
    const float cy = std::cos(rot_y), sy = std::sin(rot_y);
    const float cx = std::cos(rot_x), sx = std::sin(rot_x);
    // R = Rx * Ry (row-vector convention: v * S * Rx * Ry * T)
    Mat4 r{};
    r.m[0]  =  cy * scale;        r.m[1]  = 0.0f;       r.m[2]  = -sy * scale;       r.m[3]  = 0.0f;
    r.m[4]  =  sx * sy * scale;   r.m[5]  = cx * scale; r.m[6]  =  sx * cy * scale;  r.m[7]  = 0.0f;
    r.m[8]  =  cx * sy * scale;   r.m[9]  = -sx * scale; r.m[10] = cx * cy * scale;  r.m[11] = 0.0f;
    r.m[12] =  pos.x;             r.m[13] = pos.y;      r.m[14] =  pos.z;            r.m[15] = 1.0f;
    return r;
}

// -------------------------------------------------------------------------------------------------
// Geometry & Constant Buffer Layout
// -------------------------------------------------------------------------------------------------

struct Vertex {
    float pos[3];
    float nrm[3];
};

struct DrawCB {
    Mat4  model;
    Mat4  prev_model;
    Mat4  curr_vp_jittered;
    Mat4  curr_vp_unjittered;
    Mat4  prev_vp_unjittered;
    Mat4  clip_to_prev_clip;
    float base_color[4];
};
static_assert(sizeof(DrawCB) <= kCbSliceBytes, "DrawCB exceeds kCbSliceBytes");

void build_scene_mesh(std::vector<Vertex>& verts, std::vector<uint16_t>& indices,
                      uint32_t& floor_idx_start, uint32_t& floor_idx_count,
                      uint32_t& cube_idx_start, uint32_t& cube_idx_count) {
    verts.clear();
    indices.clear();

    // Floor plane at y = 0, [-30, +30] in X and Z.
    floor_idx_start = 0;
    const uint16_t fbase = 0;
    verts.push_back({{-30.0f, 0.0f, -30.0f}, {0.0f, 1.0f, 0.0f}});
    verts.push_back({{-30.0f, 0.0f,  30.0f}, {0.0f, 1.0f, 0.0f}});
    verts.push_back({{ 30.0f, 0.0f,  30.0f}, {0.0f, 1.0f, 0.0f}});
    verts.push_back({{ 30.0f, 0.0f, -30.0f}, {0.0f, 1.0f, 0.0f}});
    indices.insert(indices.end(), {uint16_t(fbase + 0), uint16_t(fbase + 1), uint16_t(fbase + 2),
                                   uint16_t(fbase + 0), uint16_t(fbase + 2), uint16_t(fbase + 3)});
    floor_idx_count = 6;

    // Unit cube [-0.5, +0.5]^3 with 6 flat-shaded faces (24 verts, 36 indices).
    cube_idx_start = static_cast<uint32_t>(indices.size());
    struct Face {
        float n[3];
        float v[4][3];
    };
    const Face faces[6] = {
        {{ 0,  0, -1}, {{-0.5f, -0.5f, -0.5f}, {-0.5f,  0.5f, -0.5f}, { 0.5f,  0.5f, -0.5f}, { 0.5f, -0.5f, -0.5f}}},
        {{ 0,  0,  1}, {{ 0.5f, -0.5f,  0.5f}, { 0.5f,  0.5f,  0.5f}, {-0.5f,  0.5f,  0.5f}, {-0.5f, -0.5f,  0.5f}}},
        {{-1,  0,  0}, {{-0.5f, -0.5f,  0.5f}, {-0.5f,  0.5f,  0.5f}, {-0.5f,  0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}}},
        {{ 1,  0,  0}, {{ 0.5f, -0.5f, -0.5f}, { 0.5f,  0.5f, -0.5f}, { 0.5f,  0.5f,  0.5f}, { 0.5f, -0.5f,  0.5f}}},
        {{ 0,  1,  0}, {{-0.5f,  0.5f, -0.5f}, {-0.5f,  0.5f,  0.5f}, { 0.5f,  0.5f,  0.5f}, { 0.5f,  0.5f, -0.5f}}},
        {{ 0, -1,  0}, {{-0.5f, -0.5f,  0.5f}, {-0.5f, -0.5f, -0.5f}, { 0.5f, -0.5f, -0.5f}, { 0.5f, -0.5f,  0.5f}}},
    };
    for (const auto& f : faces) {
        const uint16_t base = static_cast<uint16_t>(verts.size());
        for (int k = 0; k < 4; ++k) {
            verts.push_back({{f.v[k][0], f.v[k][1], f.v[k][2]}, {f.n[0], f.n[1], f.n[2]}});
        }
        indices.insert(indices.end(), {uint16_t(base + 0), uint16_t(base + 1), uint16_t(base + 2),
                                       uint16_t(base + 0), uint16_t(base + 2), uint16_t(base + 3)});
    }
    cube_idx_count = 36;
}

// -------------------------------------------------------------------------------------------------
// Runtime DXC shader compiler (dxcompiler.dll)
// -------------------------------------------------------------------------------------------------

bool compile_hlsl(const char* source, const wchar_t* entry, const wchar_t* target, std::vector<uint8_t>& out_dxil) {
    static ComPtr<IDxcCompiler3> s_compiler;
    if (!s_compiler) {
        HMODULE mod = LoadLibraryW(L"dxcompiler.dll");
        if (!mod) {
            mod = LoadLibraryW(L"C:\\gulfstream-work\\sdk\\dxc\\bin\\x64\\dxcompiler.dll");
        }
        if (!mod) {
            fprintf(stderr, "xlup_test: failed to load dxcompiler.dll (GetLastError=%lu)\n", GetLastError());
            return false;
        }
        auto create_fn = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(mod, "DxcCreateInstance"));
        if (!create_fn || FAILED(create_fn(CLSID_DxcCompiler, IID_PPV_ARGS(&s_compiler)))) {
            fprintf(stderr, "xlup_test: DxcCreateInstance(CLSID_DxcCompiler) failed\n");
            return false;
        }
    }

    DxcBuffer buf{};
    buf.Ptr      = source;
    buf.Size     = strlen(source);
    buf.Encoding = DXC_CP_UTF8;

    LPCWSTR args[] = {L"-E", entry, L"-T", target, L"-O3", L"-Qstrip_debug", L"-Qstrip_reflect"};
    ComPtr<IDxcResult> res;
    HRESULT hr = s_compiler->Compile(&buf, args, _countof(args), nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr) || !res) {
        fprintf(stderr, "xlup_test: IDxcCompiler3::Compile(%ls) failed: 0x%08lx\n", entry, static_cast<long>(hr));
        return false;
    }

    HRESULT status = E_FAIL;
    res->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobUtf8> err;
        if (SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr)) && err && err->GetStringLength() > 0) {
            fprintf(stderr, "xlup_test: HLSL compile error (%ls):\n%s\n", entry, err->GetStringPointer());
        }
        return false;
    }

    ComPtr<IDxcBlob> obj;
    if (FAILED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) || !obj) {
        fprintf(stderr, "xlup_test: failed to retrieve DXIL object for %ls\n", entry);
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(obj->GetBufferPointer());
    out_dxil.assign(bytes, bytes + obj->GetBufferSize());
    return true;
}

// -------------------------------------------------------------------------------------------------
// WIC PNG capture helper (converts RGBA8 -> 24bpp BGR and writes PNG via WIC)
// -------------------------------------------------------------------------------------------------

bool write_png_rgba8(const wchar_t* path, uint32_t width, uint32_t height,
                     const uint8_t* rgba_src, uint32_t src_row_pitch) {
    const uint32_t dst_stride = width * 3u;
    std::vector<uint8_t> bgr(static_cast<size_t>(dst_stride) * height);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* s = rgba_src + static_cast<size_t>(y) * src_row_pitch;
        uint8_t*       d = bgr.data() + static_cast<size_t>(y) * dst_stride;
        for (uint32_t x = 0; x < width; ++x) {
            d[x * 3 + 0] = s[x * 4 + 2];  // B
            d[x * 3 + 1] = s[x * 4 + 1];  // G
            d[x * 3 + 2] = s[x * 4 + 0];  // R
        }
    }

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(width, height);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) hr = frame->WritePixels(height, dst_stride, static_cast<UINT>(bgr.size()), bgr.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    return SUCCEEDED(hr);
}

// -------------------------------------------------------------------------------------------------
// Window helpers (places window on secondary monitor if available, without stealing focus)
// -------------------------------------------------------------------------------------------------

bool g_quit_requested = false;

LRESULT CALLBACK test_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    // Forward Windows ping message to Streamline PCL (ProgrammingGuidePCL.md §3.0).
    xlup_handle_window_message(msg);
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_quit_requested = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

struct MonitorPick {
    RECT secondary = {};
    bool found_secondary = false;
};

BOOL CALLBACK monitor_enum_cb(HMONITOR hmon, HDC, LPRECT, LPARAM lparam) {
    auto* pick = reinterpret_cast<MonitorPick*>(lparam);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi)) {
        if ((mi.dwFlags & MONITORINFOF_PRIMARY) == 0 && !pick->found_secondary) {
            pick->secondary = mi.rcWork;
            pick->found_secondary = true;
        }
    }
    return TRUE;
}

HWND create_test_window(uint32_t width, uint32_t height, bool focus) {
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &test_wnd_proc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"xlup_test_window_class";
    RegisterClassExW(&wc);

    DWORD style = WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    RECT rc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    AdjustWindowRect(&rc, style, FALSE);

    MonitorPick pick{};
    EnumDisplayMonitors(nullptr, nullptr, &monitor_enum_cb, reinterpret_cast<LPARAM>(&pick));
    int pos_x = pick.found_secondary ? (pick.secondary.left + 32) : CW_USEDEFAULT;
    int pos_y = pick.found_secondary ? (pick.secondary.top + 32) : CW_USEDEFAULT;

    HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE, wc.lpszClassName, L"xlup_test (Streamline DLSS SR + FG + Reflex)",
        style, pos_x, pos_y, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        // Streamline's DLSS-G logs "window not focused" and does not generate frames for an unfocused window.
        // Default stays non-activating (the user works on this PC); --focus is for explicit FG verification runs.
        if (focus) {
            LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
            SetForegroundWindow(hwnd);
        }
    }
    return hwnd;
}

// -------------------------------------------------------------------------------------------------
// D3D12 resource helpers
// -------------------------------------------------------------------------------------------------

void transition_state(ID3D12GraphicsCommandList* cl, ID3D12Resource* res,
                      D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES dst) {
    if (cur == dst) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter  = dst;
    cl->ResourceBarrier(1, &b);
    cur = dst;
}

ComPtr<ID3D12Resource> create_tex2d(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state,
                                    const D3D12_CLEAR_VALUE* clear_val) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width            = w;
    rd.Height           = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels        = 1;
    rd.Format           = fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags            = flags;

    ComPtr<ID3D12Resource> res;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, clear_val, IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: CreateCommittedResource(Tex2D %ux%u fmt=%u) failed: 0x%08lx\n",
                w, h, static_cast<unsigned>(fmt), static_cast<long>(hr));
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12Resource> create_buffer(ID3D12Device* dev, uint64_t bytes, D3D12_HEAP_TYPE heap_type,
                                     D3D12_RESOURCE_STATES init_state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = bytes;
    rd.Height           = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels        = 1;
    rd.Format           = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> res;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: CreateCommittedResource(Buffer %llu) failed: 0x%08lx\n",
                static_cast<unsigned long long>(bytes), static_cast<long>(hr));
        return nullptr;
    }
    return res;
}

// -------------------------------------------------------------------------------------------------
// CLI options & logging
// -------------------------------------------------------------------------------------------------

struct TestOptions {
    double           seconds          = 5.0;
    xlup_quality     quality          = xlup_quality::quality;
    bool             fg_on            = true;
    xlup_reflex_mode reflex_mode      = xlup_reflex_mode::low_latency;
    uint32_t         width            = 1280;
    uint32_t         height           = 720;
    bool             verify_signature = true;
    bool             focus            = false;  // DLSS-G only interpolates while the window has focus
    std::wstring     capture_dir;
    std::wstring     sl_dir;
};

std::wstring widen(const char* s) {
    if (!s || !s[0]) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), n);
    return out;
}

bool parse_args(int argc, char** argv, TestOptions& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto need_val = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                fprintf(stderr, "xlup_test: missing argument for %s\n", flag);
                return nullptr;
            }
            return argv[++i];
        };
        if (strcmp(a, "--seconds") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            opt.seconds = atof(v);
            if (opt.seconds <= 0.0) {
                fprintf(stderr, "xlup_test: --seconds must be > 0\n");
                return false;
            }
        } else if (strcmp(a, "--quality") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            if (_stricmp(v, "perf") == 0 || _stricmp(v, "performance") == 0) opt.quality = xlup_quality::performance;
            else if (_stricmp(v, "balanced") == 0) opt.quality = xlup_quality::balanced;
            else if (_stricmp(v, "quality") == 0) opt.quality = xlup_quality::quality;
            else if (_stricmp(v, "dlaa") == 0) opt.quality = xlup_quality::dlaa;
            else if (_stricmp(v, "ultraperf") == 0) opt.quality = xlup_quality::ultra_performance;
            else if (_stricmp(v, "ultraquality") == 0) opt.quality = xlup_quality::ultra_quality;
            else if (_stricmp(v, "off") == 0) opt.quality = xlup_quality::off;
            else {
                fprintf(stderr, "xlup_test: unknown --quality '%s'\n", v);
                return false;
            }
        } else if (strcmp(a, "--fg") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            if (_stricmp(v, "on") == 0) opt.fg_on = true;
            else if (_stricmp(v, "off") == 0) opt.fg_on = false;
            else {
                fprintf(stderr, "xlup_test: --fg expects on|off\n");
                return false;
            }
        } else if (strcmp(a, "--reflex") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            if (_stricmp(v, "on") == 0) opt.reflex_mode = xlup_reflex_mode::low_latency;
            else if (_stricmp(v, "boost") == 0) opt.reflex_mode = xlup_reflex_mode::low_latency_boost;
            else if (_stricmp(v, "off") == 0) opt.reflex_mode = xlup_reflex_mode::off;
            else {
                fprintf(stderr, "xlup_test: --reflex expects on|boost|off\n");
                return false;
            }
        } else if (strcmp(a, "--capture") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            opt.capture_dir = widen(v);
        } else if (strcmp(a, "--width") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            opt.width = static_cast<uint32_t>(atoi(v));
        } else if (strcmp(a, "--height") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            opt.height = static_cast<uint32_t>(atoi(v));
        } else if (strcmp(a, "--sl-dir") == 0) {
            const char* v = need_val(a);
            if (!v) return false;
            opt.sl_dir = widen(v);
        } else if (strcmp(a, "--focus") == 0) {
            opt.focus = true;
        } else if (strcmp(a, "--no-verify") == 0) {
            opt.verify_signature = false;
        } else {
            fprintf(stderr, "xlup_test: unknown option '%s'\n", a);
            return false;
        }
    }
    if (opt.width < 64 || opt.height < 64) {
        fprintf(stderr, "xlup_test: invalid resolution %ux%u\n", opt.width, opt.height);
        return false;
    }
    return true;
}

void test_log_cb(int level, const char* msg) {
    if (level >= 2) {
        fprintf(stderr, "[xlup][ERR] %s\n", msg);
    } else if (level == 1) {
        fprintf(stderr, "[xlup][WRN] %s\n", msg);
    }
}

struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12Resource>         cb_upload;
    uint8_t*                       cb_mapped = nullptr;

    ComPtr<ID3D12Resource>         color_in;
    ComPtr<ID3D12Resource>         mvec;
    ComPtr<ID3D12Resource>         depth;
    ComPtr<ID3D12Resource>         color_out;
    ComPtr<ID3D12Resource>         hudless;

    D3D12_RESOURCE_STATES          st_color_in  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES          st_mvec      = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES          st_depth     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES          st_color_out = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES          st_hudless   = D3D12_RESOURCE_STATE_COPY_SOURCE;

    uint64_t                       fence_val = 0;
};

}  // namespace

int main(int argc, char** argv) {
    TestOptions opt{};
    if (!parse_args(argc, argv, opt)) {
        fprintf(stderr,
                "Usage: xlup_test [--seconds N] [--quality perf|balanced|quality|dlaa|off] "
                "[--fg on|off] [--reflex on|boost|off] [--capture <folder>]\n");
        return 2;
    }

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // 1. Create Win32 window.
    HWND hwnd = create_test_window(opt.width, opt.height, opt.focus);
    if (!hwnd) {
        fprintf(stderr, "xlup_test: CreateWindowExW failed\n");
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }

    // 2. Create native DXGI factory, select high-performance adapter, and create D3D12 device.
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: CreateDXGIFactory2 failed: 0x%08lx\n", static_cast<long>(hr));
        DestroyWindow(hwnd);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }

    BOOL tearing_supported = FALSE;
    {
        ComPtr<IDXGIFactory5> f5;
        if (SUCCEEDED(factory.As(&f5))) {
            f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing_supported, sizeof(tearing_supported));
        }
    }

    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: EnumAdapterByGpuPreference failed: 0x%08lx\n", static_cast<long>(hr));
        DestroyWindow(hwnd);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }
    DXGI_ADAPTER_DESC1 adesc{};
    adapter->GetDesc1(&adesc);
    printf("xlup_test: adapter \"%ls\" (%ux%u)\n", adesc.Description, opt.width, opt.height);

    ComPtr<ID3D12Device> device;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_2, IID_PPV_ARGS(&device));
    if (FAILED(hr)) {
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device));
    }
    if (FAILED(hr)) {
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
    }
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: D3D12CreateDevice failed: 0x%08lx\n", static_cast<long>(hr));
        DestroyWindow(hwnd);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }

    // 3. Initialize xlup (Streamline manual hooking) BEFORE creating command queue & swap chain
    // (ProgrammingGuideManualHooking.md §3.0 & §4.1).
    xlup_init_info init_info{};
    init_info.device           = device.Get();
    init_info.adapter_luid     = adesc.AdapterLuid;
    init_info.streamline_dir   = opt.sl_dir.empty() ? nullptr : opt.sl_dir.c_str();
    init_info.log_data_dir     = L".";
    init_info.features         = XLUP_FEATURE_ALL;
    init_info.enable_ota       = true;
    init_info.verify_signature = opt.verify_signature;
    init_info.initial_reflex   = opt.reflex_mode;
    init_info.log_callback     = &test_log_cb;

    const bool sl_ok = xlup_init(init_info);
    if (!sl_ok) {
        xlup_stats st{};
        xlup_get_stats(&st);
        fprintf(stderr, "xlup_test: xlup_init failed: %s\n", st.last_error[0] ? st.last_error : "no Streamline features available");
        DestroyWindow(hwnd);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }

    // Declare swapchain before xlup_guard so xlup_guard ALWAYS runs xlup_swapchain_destroying() +
    // swapchain.Reset() + xlup_shutdown() BEFORE D3D12 device/factory destructors, even on early failure.
    ComPtr<IDXGISwapChain1> swapchain;
    struct XlupGuard {
        ComPtr<IDXGISwapChain1>* sc = nullptr;
        HWND                     w  = nullptr;
        HRESULT                  ch = E_FAIL;
        bool                     active = true;
        ~XlupGuard() {
            if (!active) return;
            xlup_swapchain_destroying();
            if (sc) sc->Reset();
            xlup_shutdown();
            if (w) DestroyWindow(w);
            if (SUCCEEDED(ch)) CoUninitialize();
        }
    } xlup_guard{&swapchain, hwnd, com_hr, true};

    // 4. Create direct command queue via xlup_create_command_queue (hooks eID3D12Device_CreateCommandQueue).
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    hr = xlup_create_command_queue(&qdesc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: xlup_create_command_queue failed: 0x%08lx\n", static_cast<long>(hr));
        return 1;
    }

    // 5. Create swap chain via xlup_create_swapchain_for_hwnd (hooks eIDXGIFactory_CreateSwapChainForHwnd
    // so DLSS-G attaches). Per ProgrammingGuideDLSS_G.md §12.1, do NOT set FRAME_LATENCY_WAITABLE_OBJECT.
    DXGI_SWAP_CHAIN_DESC1 sc_desc{};
    sc_desc.Width       = opt.width;
    sc_desc.Height      = opt.height;
    sc_desc.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.SampleDesc  = {1, 0};
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = kBackBuffers;
    sc_desc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc_desc.Flags       = tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

    hr = xlup_create_swapchain_for_hwnd(factory.Get(), queue.Get(), hwnd, &sc_desc, nullptr, nullptr, &swapchain);
    if (FAILED(hr)) {
        fprintf(stderr, "xlup_test: xlup_create_swapchain_for_hwnd failed: 0x%08lx\n", static_cast<long>(hr));
        return 1;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    xlup_swapchain_created(swapchain.Get());

    // 6. Query optimal render size and jitter phase count.
    xlup_render_size rsize{};
    if (!xlup_optimal_render_size(opt.width, opt.height, opt.quality, &rsize)) {
        fprintf(stderr, "xlup_test: xlup_optimal_render_size failed\n");
        return 1;
    }
    const uint32_t render_w = rsize.render_w;
    const uint32_t render_h = rsize.render_h;
    const uint32_t jitter_phases = xlup_jitter_phase_count(render_w, opt.width);
    printf("xlup_test: render %ux%u -> output %ux%u (SL optimal=%s, jitter phases=%u)\n",
           render_w, render_h, opt.width, opt.height, rsize.from_streamline ? "yes" : "fallback", jitter_phases);

    // Enable or disable DLSS Frame Generation & Reflex as requested.
    xlup_set_reflex_mode(opt.reflex_mode, 0);
    xlup_set_frame_generation(opt.fg_on);

    // 7. Compile embedded HLSL shaders at runtime via dxcompiler.dll.
    std::vector<uint8_t> scene_vs, scene_ps, sky_vs, sky_ps, blit_vs, blit_ps;
    if (!compile_hlsl(kSceneHlsl, L"scene_vs", L"vs_6_0", scene_vs) ||
        !compile_hlsl(kSceneHlsl, L"scene_ps", L"ps_6_0", scene_ps) ||
        !compile_hlsl(kSceneHlsl, L"sky_vs",   L"vs_6_0", sky_vs)   ||
        !compile_hlsl(kSceneHlsl, L"sky_ps",   L"ps_6_0", sky_ps)   ||
        !compile_hlsl(kBlitHlsl,  L"blit_vs",  L"vs_6_0", blit_vs)  ||
        !compile_hlsl(kBlitHlsl,  L"blit_ps",  L"ps_6_0", blit_ps)) {
        return 1;
    }

    // 8. Build root signatures and PSOs.
    ComPtr<ID3D12RootSignature> scene_rs, blit_rs;
    {
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp.Descriptor.ShaderRegister = 0;
        rp.ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1;
        rsd.pParameters   = &rp;
        rsd.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> blob, err;
        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        if (SUCCEEDED(hr)) {
            hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&scene_rs));
        }
        if (FAILED(hr)) {
            fprintf(stderr, "xlup_test: scene CreateRootSignature failed: 0x%08lx\n", static_cast<long>(hr));
            return 1;
        }
    }
    {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors                    = 1;
        range.BaseShaderRegister                = 0;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp.DescriptorTable.NumDescriptorRanges = 1;
        rp.DescriptorTable.pDescriptorRanges   = &range;
        rp.ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC smp{};
        smp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.ComparisonFunc   = D3D12_COMPARISON_FUNC_NEVER;
        smp.MaxLOD           = D3D12_FLOAT32_MAX;
        smp.ShaderRegister   = 0;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters     = 1;
        rsd.pParameters       = &rp;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers   = &smp;

        ComPtr<ID3DBlob> blob, err;
        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        if (SUCCEEDED(hr)) {
            hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&blit_rs));
        }
        if (FAILED(hr)) {
            fprintf(stderr, "xlup_test: blit CreateRootSignature failed: 0x%08lx\n", static_cast<long>(hr));
            return 1;
        }
    }

    ComPtr<ID3D12PipelineState> scene_pso, sky_pso, blit_pso;
    {
        D3D12_INPUT_ELEMENT_DESC layout[2] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature        = scene_rs.Get();
        pso.VS                    = {scene_vs.data(), scene_vs.size()};
        pso.PS                    = {scene_ps.data(), scene_ps.size()};
        pso.InputLayout           = {layout, _countof(layout)};
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.SampleMask            = UINT_MAX;
        pso.SampleDesc            = {1, 0};
        pso.NumRenderTargets      = 2;
        pso.RTVFormats[0]         = DXGI_FORMAT_R16G16B16A16_FLOAT;
        pso.RTVFormats[1]         = DXGI_FORMAT_R16G16_FLOAT;
        pso.DSVFormat             = DXGI_FORMAT_D32_FLOAT;

        pso.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode        = D3D12_CULL_MODE_BACK;
        pso.RasterizerState.DepthClipEnable = TRUE;

        for (int i = 0; i < 2; ++i) {
            pso.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }

        // Reversed-Z: closer fragments have LARGER depth values.
        pso.DepthStencilState.DepthEnable    = TRUE;
        pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

        hr = device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&scene_pso));
        if (FAILED(hr)) {
            fprintf(stderr, "xlup_test: scene PSO failed: 0x%08lx\n", static_cast<long>(hr));
            return 1;
        }

        // Sky PSO: fullscreen triangle at z == 0.0f, passes only where depth == 0.0f (background).
        pso.InputLayout                      = {nullptr, 0};
        pso.VS                               = {sky_vs.data(), sky_vs.size()};
        pso.PS                               = {sky_ps.data(), sky_ps.size()};
        pso.RasterizerState.CullMode         = D3D12_CULL_MODE_NONE;
        pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        hr = device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&sky_pso));
        if (FAILED(hr)) {
            fprintf(stderr, "xlup_test: sky PSO failed: 0x%08lx\n", static_cast<long>(hr));
            return 1;
        }

        // Blit / tonemap PSO: outputs RGBA8 HUD-less buffer.
        D3D12_GRAPHICS_PIPELINE_STATE_DESC bpso{};
        bpso.pRootSignature                             = blit_rs.Get();
        bpso.VS                                         = {blit_vs.data(), blit_vs.size()};
        bpso.PS                                         = {blit_ps.data(), blit_ps.size()};
        bpso.PrimitiveTopologyType                      = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        bpso.SampleMask                                 = UINT_MAX;
        bpso.SampleDesc                                 = {1, 0};
        bpso.NumRenderTargets                           = 1;
        bpso.RTVFormats[0]                              = DXGI_FORMAT_R8G8B8A8_UNORM;
        bpso.RasterizerState.FillMode                   = D3D12_FILL_MODE_SOLID;
        bpso.RasterizerState.CullMode                   = D3D12_CULL_MODE_NONE;
        bpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        hr = device->CreateGraphicsPipelineState(&bpso, IID_PPV_ARGS(&blit_pso));
        if (FAILED(hr)) {
            fprintf(stderr, "xlup_test: blit PSO failed: 0x%08lx\n", static_cast<long>(hr));
            return 1;
        }
    }

    // 9. Descriptor heaps: RTV (3 per slot: color_in, mvec, hudless), DSV (1 per slot),
    // shader-visible SRV (2 per slot: color_out, color_in).
    ComPtr<ID3D12DescriptorHeap> rtv_heap, dsv_heap, srv_heap;
    {
        D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        d.NumDescriptors = kFramesInFlight * 3;
        device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&rtv_heap));

        d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        d.NumDescriptors = kFramesInFlight;
        device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&dsv_heap));

        d.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        d.NumDescriptors = kFramesInFlight * 2;
        d.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&srv_heap));
    }
    const UINT rtv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT dsv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const UINT srv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // 10. Create per-frame-in-flight resources (2 slots so DLSS-G eValidUntilPresent has zero race).
    FrameSlot slots[kFramesInFlight];
    for (uint32_t s = 0; s < kFramesInFlight; ++s) {
        FrameSlot& fs = slots[s];
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&fs.alloc));
        if (FAILED(hr)) return 1;

        fs.cb_upload = create_buffer(device.Get(), kDrawsPerFrame * kCbSliceBytes,
                                     D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!fs.cb_upload) return 1;
        D3D12_RANGE empty_read{0, 0};
        hr = fs.cb_upload->Map(0, &empty_read, reinterpret_cast<void**>(&fs.cb_mapped));
        if (FAILED(hr)) return 1;

        D3D12_CLEAR_VALUE cv_color{};
        cv_color.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        D3D12_CLEAR_VALUE cv_mvec{};
        cv_mvec.Format = DXGI_FORMAT_R16G16_FLOAT;
        D3D12_CLEAR_VALUE cv_depth{};
        cv_depth.Format               = DXGI_FORMAT_D32_FLOAT;
        cv_depth.DepthStencil.Depth   = 0.0f;  // Reversed-Z far clear value.
        D3D12_CLEAR_VALUE cv_hudless{};
        cv_hudless.Format = DXGI_FORMAT_R8G8B8A8_UNORM;

        fs.color_in  = create_tex2d(device.Get(), render_w, render_h, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, fs.st_color_in, &cv_color);
        fs.mvec      = create_tex2d(device.Get(), render_w, render_h, DXGI_FORMAT_R16G16_FLOAT,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, fs.st_mvec, &cv_mvec);
        // R32_TYPELESS allows both D32_FLOAT DSV and R32_FLOAT SRV (required for Streamline to read depth).
        fs.depth     = create_tex2d(device.Get(), render_w, render_h, DXGI_FORMAT_R32_TYPELESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, fs.st_depth, &cv_depth);
        // DLSS SR writes output via UAV compute shader -> ALLOW_UNORDERED_ACCESS is mandatory.
        fs.color_out = create_tex2d(device.Get(), opt.width, opt.height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                    fs.st_color_out, &cv_color);
        fs.hudless   = create_tex2d(device.Get(), opt.width, opt.height, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, fs.st_hudless, &cv_hudless);
        if (!fs.color_in || !fs.mvec || !fs.depth || !fs.color_out || !fs.hudless) return 1;

        D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv0.ptr += static_cast<SIZE_T>(s * 3) * rtv_inc;
        device->CreateRenderTargetView(fs.color_in.Get(), nullptr, rtv0);
        rtv0.ptr += rtv_inc;
        device->CreateRenderTargetView(fs.mvec.Get(), nullptr, rtv0);
        rtv0.ptr += rtv_inc;
        device->CreateRenderTargetView(fs.hudless.Get(), nullptr, rtv0);

        D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        dsv0.ptr += static_cast<SIZE_T>(s) * dsv_inc;
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format        = DXGI_FORMAT_D32_FLOAT;
        dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(fs.depth.Get(), &dsvd, dsv0);

        D3D12_CPU_DESCRIPTOR_HANDLE srv0 = srv_heap->GetCPUDescriptorHandleForHeapStart();
        srv0.ptr += static_cast<SIZE_T>(s * 2) * srv_inc;
        device->CreateShaderResourceView(fs.color_out.Get(), nullptr, srv0);
        srv0.ptr += srv_inc;
        device->CreateShaderResourceView(fs.color_in.Get(), nullptr, srv0);
    }

    // 11. Upload static floor + cube vertex/index buffers into upload-heap buffers (simple, small).
    std::vector<Vertex> verts;
    std::vector<uint16_t> indices;
    uint32_t floor_start = 0, floor_count = 0, cube_start = 0, cube_count = 0;
    build_scene_mesh(verts, indices, floor_start, floor_count, cube_start, cube_count);

    ComPtr<ID3D12Resource> vb = create_buffer(device.Get(), verts.size() * sizeof(Vertex),
                                              D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    ComPtr<ID3D12Resource> ib = create_buffer(device.Get(), indices.size() * sizeof(uint16_t),
                                              D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!vb || !ib) return 1;
    {
        void* p = nullptr;
        D3D12_RANGE r{0, 0};
        vb->Map(0, &r, &p);
        memcpy(p, verts.data(), verts.size() * sizeof(Vertex));
        vb->Unmap(0, nullptr);
        ib->Map(0, &r, &p);
        memcpy(p, indices.data(), indices.size() * sizeof(uint16_t));
        ib->Unmap(0, nullptr);
    }
    D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), static_cast<UINT>(verts.size() * sizeof(Vertex)), sizeof(Vertex)};
    D3D12_INDEX_BUFFER_VIEW  ibv{ib->GetGPUVirtualAddress(), static_cast<UINT>(indices.size() * sizeof(uint16_t)), DXGI_FORMAT_R16_UINT};

    // 12. Optional PNG readback buffer (--capture).
    ComPtr<ID3D12Resource> readback_buf;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT capture_fp{};
    if (!opt.capture_dir.empty()) {
        CreateDirectoryW(opt.capture_dir.c_str(), nullptr);
        D3D12_RESOURCE_DESC hd = slots[0].hudless->GetDesc();
        UINT64 total_bytes = 0;
        device->GetCopyableFootprints(&hd, 0, 1, 0, &capture_fp, nullptr, nullptr, &total_bytes);
        readback_buf = create_buffer(device.Get(), total_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!readback_buf) return 1;
    }

    // 13. Command list & fence.
    ComPtr<ID3D12GraphicsCommandList> cmd_list;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cmd_list));
    if (FAILED(hr)) return 1;
    cmd_list->Close();

    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) return 1;
    HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fence_counter = 0;

    auto wait_fence = [&](uint64_t target) -> bool {
        if (target == 0 || fence->GetCompletedValue() >= target) return true;
        fence->SetEventOnCompletion(target, fence_event);
        if (WaitForSingleObject(fence_event, 10000) != WAIT_OBJECT_0) {
            fprintf(stderr, "xlup_test: GPU fence timeout waiting for %llu\n", static_cast<unsigned long long>(target));
            return false;
        }
        return true;
    };

    // 14. Main render loop.
    LARGE_INTEGER qpf{}, t_start{}, t_prev{};
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&t_start);
    t_prev = t_start;

    const float fov_y   = 60.0f * (3.14159265f / 180.0f);
    const float aspect  = static_cast<float>(opt.width) / static_cast<float>(opt.height);
    const float near_z  = 0.1f;
    const float far_z   = 200.0f;
    const Mat4  proj_unjittered = mat_perspective_lh_reversed_z(fov_y, aspect, near_z, far_z);
    const Mat4  inv_proj        = mat_invert(proj_unjittered);

    Mat4 prev_vp_unjittered = mat_identity();
    Mat4 prev_cube_models[kNumCubes];
    for (auto& m : prev_cube_models) m = mat_identity();

    const float cube_colors[kNumCubes][3] = {
        {0.92f, 0.24f, 0.22f},
        {0.22f, 0.85f, 0.35f},
        {0.22f, 0.52f, 0.96f},
        {0.96f, 0.78f, 0.18f},
    };

    std::vector<double> frame_times_ms;
    frame_times_ms.reserve(4096);

    uint64_t frame_idx    = 0;
    double   next_capture = 1.0;
    uint32_t capture_idx  = 0;
    bool     fatal_error  = false;
    std::string fatal_reason;

    while (!g_quit_requested) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_quit_requested) break;

        LARGE_INTEGER t_now{};
        QueryPerformanceCounter(&t_now);
        const double elapsed_s = static_cast<double>(t_now.QuadPart - t_start.QuadPart) / static_cast<double>(qpf.QuadPart);
        if (elapsed_s >= opt.seconds) break;

        if (frame_idx > 0) {
            const double dt_ms = static_cast<double>(t_now.QuadPart - t_prev.QuadPart) * 1000.0 / static_cast<double>(qpf.QuadPart);
            frame_times_ms.push_back(dt_ms);
        }
        t_prev = t_now;

        // Frame begin: Streamline frame token + Reflex sleep (ProgrammingGuideReflex.md §5.0).
        xlup_frame_begin(frame_idx);
        xlup_marker_sim_start();

        // Update orbiting camera and rotating cubes (deterministic time progression).
        const float t = static_cast<float>(elapsed_s);
        const Vec3 cam_pos{std::sin(t * 0.45f) * 8.5f, 4.2f + std::sin(t * 0.7f) * 0.6f, -std::cos(t * 0.45f) * 8.5f};
        const Vec3 cam_tgt{0.0f, 1.3f, 0.0f};
        Vec3 cam_right{}, cam_up{}, cam_fwd{};
        const Mat4 view = mat_look_at_lh(cam_pos, cam_tgt, {0.0f, 1.0f, 0.0f}, cam_right, cam_up, cam_fwd);

        // Halton(2, 3) subpixel jitter offset in [-0.5, +0.5] render pixels.
        float jx = 0.0f, jy = 0.0f;
        if (opt.quality != xlup_quality::off) {
            xlup_jitter_offset(frame_idx, jitter_phases, &jx, &jy);
        }
        Mat4 proj_jittered = proj_unjittered;
        // Row-vector convention: clip.x = x*sx + z*P[2][0], so NDC shifts by +P[2][0], +P[2][1].
        // Shifting projection by (-2*jx/W, +2*jy/H) matches Streamline's jitterOffset = (+jx, +jy).
        proj_jittered.m[8] += -2.0f * jx / static_cast<float>(render_w);
        proj_jittered.m[9] += +2.0f * jy / static_cast<float>(render_h);

        const Mat4 curr_vp_unjittered = mat_mul(view, proj_unjittered);
        const Mat4 curr_vp_jittered   = mat_mul(view, proj_jittered);
        if (frame_idx == 0) {
            prev_vp_unjittered = curr_vp_unjittered;
        }
        const Mat4 clip_to_prev_clip = mat_mul(mat_invert(curr_vp_unjittered), prev_vp_unjittered);
        const Mat4 prev_clip_to_clip = mat_invert(clip_to_prev_clip);

        Mat4 curr_cube_models[kNumCubes];
        for (uint32_t c = 0; c < kNumCubes; ++c) {
            const float cf     = static_cast<float>(c);
            const float angle  = t * (0.9f + 0.25f * cf) + cf * 1.5707963f;
            const float radius = 2.6f;
            const Vec3 pos{std::cos(angle) * radius, 1.3f + 0.55f * std::sin(t * 1.6f + cf), std::sin(angle) * radius};
            curr_cube_models[c] = mat_trs(pos, t * (1.2f + 0.3f * cf), t * (0.7f + 0.2f * cf), 1.15f);
            if (frame_idx == 0) {
                prev_cube_models[c] = curr_cube_models[c];
            }
        }

        // Upload Streamline common constants ONCE per frame as early as possible (ProgrammingGuideDLSS_G.md §7.0).
        xlup_constants consts{};
        memcpy(consts.camera_view_to_clip, proj_unjittered.m, sizeof(consts.camera_view_to_clip));
        memcpy(consts.clip_to_camera_view, inv_proj.m, sizeof(consts.clip_to_camera_view));
        memcpy(consts.clip_to_prev_clip, clip_to_prev_clip.m, sizeof(consts.clip_to_prev_clip));
        memcpy(consts.prev_clip_to_clip, prev_clip_to_clip.m, sizeof(consts.prev_clip_to_clip));
        consts.jitter_offset[0]       = jx;
        consts.jitter_offset[1]       = jy;
        consts.mvec_scale[0]          = 1.0f;  // Shader writes prev_uv - curr_uv directly in [-1, 1] UV range.
        consts.mvec_scale[1]          = 1.0f;
        consts.camera_pos[0]          = cam_pos.x;   consts.camera_pos[1]   = cam_pos.y;   consts.camera_pos[2]   = cam_pos.z;
        consts.camera_up[0]           = cam_up.x;    consts.camera_up[1]    = cam_up.y;    consts.camera_up[2]    = cam_up.z;
        consts.camera_right[0]        = cam_right.x; consts.camera_right[1] = cam_right.y; consts.camera_right[2] = cam_right.z;
        consts.camera_fwd[0]          = cam_fwd.x;   consts.camera_fwd[1]   = cam_fwd.y;   consts.camera_fwd[2]   = cam_fwd.z;
        consts.camera_near            = near_z;
        consts.camera_far             = far_z;
        consts.camera_fov_rad         = fov_y;
        consts.camera_aspect          = aspect;
        consts.depth_inverted         = true;
        consts.camera_motion_included = true;
        consts.motion_vectors_3d      = false;
        consts.reset                  = (frame_idx == 0);
        consts.motion_vectors_jittered = false;
        consts.frame_index            = frame_idx;
        xlup_set_constants(consts);

        xlup_marker_sim_end();

        // Wait for this frame slot to finish on GPU before overwriting its command allocator & targets.
        const uint32_t s = static_cast<uint32_t>(frame_idx % kFramesInFlight);
        FrameSlot& fs = slots[s];
        if (!wait_fence(fs.fence_val)) {
            fatal_error  = true;
            fatal_reason = "GPU fence wait timed out";
            break;
        }

        // Write per-draw constant buffer slices for this slot.
        auto write_cb = [&](uint32_t slice, const Mat4& m, const Mat4& pm, float r, float g, float b, float flag) {
            DrawCB cb{};
            cb.model              = m;
            cb.prev_model         = pm;
            cb.curr_vp_jittered   = curr_vp_jittered;
            cb.curr_vp_unjittered = curr_vp_unjittered;
            cb.prev_vp_unjittered = prev_vp_unjittered;
            cb.clip_to_prev_clip  = clip_to_prev_clip;
            cb.base_color[0]      = r;
            cb.base_color[1]      = g;
            cb.base_color[2]      = b;
            cb.base_color[3]      = flag;
            memcpy(fs.cb_mapped + static_cast<size_t>(slice) * kCbSliceBytes, &cb, sizeof(cb));
        };
        write_cb(0, mat_identity(), mat_identity(), 0.0f, 0.0f, 0.0f, 0.0f);  // sky
        write_cb(1, mat_identity(), mat_identity(), 1.0f, 1.0f, 1.0f, 1.0f);  // grid floor
        for (uint32_t c = 0; c < kNumCubes; ++c) {
            write_cb(2 + c, curr_cube_models[c], prev_cube_models[c],
                     cube_colors[c][0], cube_colors[c][1], cube_colors[c][2], 0.0f);
        }

        hr = fs.alloc->Reset();
        if (SUCCEEDED(hr)) hr = cmd_list->Reset(fs.alloc.Get(), nullptr);
        if (FAILED(hr)) {
            fatal_error  = true;
            fatal_reason = "Command list Reset failed";
            break;
        }

        // Pass 1: Render scene (floor + cubes + sky) at render resolution with jitter.
        transition_state(cmd_list.Get(), fs.color_in.Get(), fs.st_color_in, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition_state(cmd_list.Get(), fs.mvec.Get(), fs.st_mvec, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition_state(cmd_list.Get(), fs.depth.Get(), fs.st_depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);

        D3D12_CPU_DESCRIPTOR_HANDLE rtv_color = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv_color.ptr += static_cast<SIZE_T>(s * 3 + 0) * rtv_inc;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_mvec = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv_mvec.ptr += static_cast<SIZE_T>(s * 3 + 1) * rtv_inc;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_hudless = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv_hudless.ptr += static_cast<SIZE_T>(s * 3 + 2) * rtv_inc;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        dsv.ptr += static_cast<SIZE_T>(s) * dsv_inc;

        const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        cmd_list->ClearRenderTargetView(rtv_color, zero4, 0, nullptr);
        cmd_list->ClearRenderTargetView(rtv_mvec, zero4, 0, nullptr);
        cmd_list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);

        const D3D12_CPU_DESCRIPTOR_HANDLE scene_rtvs[2] = {rtv_color, rtv_mvec};
        cmd_list->OMSetRenderTargets(2, scene_rtvs, FALSE, &dsv);
        D3D12_VIEWPORT vp_render{0.0f, 0.0f, static_cast<float>(render_w), static_cast<float>(render_h), 0.0f, 1.0f};
        D3D12_RECT     sc_render{0, 0, static_cast<LONG>(render_w), static_cast<LONG>(render_h)};
        cmd_list->RSSetViewports(1, &vp_render);
        cmd_list->RSSetScissorRects(1, &sc_render);

        cmd_list->SetGraphicsRootSignature(scene_rs.Get());
        cmd_list->SetPipelineState(scene_pso.Get());
        cmd_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd_list->IASetVertexBuffers(0, 1, &vbv);
        cmd_list->IASetIndexBuffer(&ibv);

        const D3D12_GPU_VIRTUAL_ADDRESS cb_base = fs.cb_upload->GetGPUVirtualAddress();
        // Floor
        cmd_list->SetGraphicsRootConstantBufferView(0, cb_base + 1ull * kCbSliceBytes);
        cmd_list->DrawIndexedInstanced(floor_count, 1, floor_start, 0, 0);
        // Cubes
        for (uint32_t c = 0; c < kNumCubes; ++c) {
            cmd_list->SetGraphicsRootConstantBufferView(0, cb_base + static_cast<uint64_t>(2 + c) * kCbSliceBytes);
            cmd_list->DrawIndexedInstanced(cube_count, 1, cube_start, 0, 0);
        }
        // Sky background (exact camera motion vectors at far depth)
        cmd_list->SetPipelineState(sky_pso.Get());
        cmd_list->SetGraphicsRootConstantBufferView(0, cb_base + 0ull * kCbSliceBytes);
        cmd_list->DrawInstanced(3, 1, 0, 0);

        // Pass 2: DLSS Super Resolution upscale (render_w x render_h -> opt.width x opt.height).
        transition_state(cmd_list.Get(), fs.color_in.Get(), fs.st_color_in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition_state(cmd_list.Get(), fs.mvec.Get(), fs.st_mvec, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition_state(cmd_list.Get(), fs.depth.Get(), fs.st_depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition_state(cmd_list.Get(), fs.color_out.Get(), fs.st_color_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        bool upscaled = false;
        if (opt.quality != xlup_quality::off) {
            xlup_upscale_inputs up{};
            up.color_in        = fs.color_in.Get();
            up.color_in_state  = fs.st_color_in;
            up.depth           = fs.depth.Get();
            up.depth_state     = fs.st_depth;
            up.motion_vectors  = fs.mvec.Get();
            up.mvec_state      = fs.st_mvec;
            up.color_out       = fs.color_out.Get();
            up.color_out_state = fs.st_color_out;
            up.quality         = opt.quality;
            up.output_width    = opt.width;
            up.output_height   = opt.height;
            up.hdr             = true;
            up.auto_exposure   = true;
            upscaled = xlup_upscale(cmd_list.Get(), up);
        }

        // Pass 3: Tonemap + linear->sRGB into HUD-less RGBA8 buffer.
        // Per ProgrammingGuideManualHooking.md §7.0, explicitly re-bind descriptor heap, root sig, and PSO
        // after xlup_upscale() because Streamline does not track/restore CL state in manual hooking mode.
        if (upscaled) {
            transition_state(cmd_list.Get(), fs.color_out.Get(), fs.st_color_out, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        } else {
            transition_state(cmd_list.Get(), fs.color_in.Get(), fs.st_color_in, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        transition_state(cmd_list.Get(), fs.hudless.Get(), fs.st_hudless, D3D12_RESOURCE_STATE_RENDER_TARGET);

        ID3D12DescriptorHeap* heaps[1] = {srv_heap.Get()};
        cmd_list->SetDescriptorHeaps(1, heaps);
        cmd_list->SetGraphicsRootSignature(blit_rs.Get());
        cmd_list->SetPipelineState(blit_pso.Get());
        cmd_list->OMSetRenderTargets(1, &rtv_hudless, FALSE, nullptr);
        D3D12_VIEWPORT vp_out{0.0f, 0.0f, static_cast<float>(opt.width), static_cast<float>(opt.height), 0.0f, 1.0f};
        D3D12_RECT     sc_out{0, 0, static_cast<LONG>(opt.width), static_cast<LONG>(opt.height)};
        cmd_list->RSSetViewports(1, &vp_out);
        cmd_list->RSSetScissorRects(1, &sc_out);
        cmd_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu = srv_heap->GetGPUDescriptorHandleForHeapStart();
        srv_gpu.ptr += static_cast<UINT64>(s * 2 + (upscaled ? 0 : 1)) * srv_inc;
        cmd_list->SetGraphicsRootDescriptorTable(0, srv_gpu);
        cmd_list->DrawInstanced(3, 1, 0, 0);

        // Pass 4: Copy HUD-less RGBA8 to the current swap-chain backbuffer (obtained via xlup hooks!).
        const UINT bb_idx = xlup_swapchain_get_current_back_buffer_index(swapchain.Get());
        ComPtr<ID3D12Resource> backbuffer;
        hr = xlup_swapchain_get_buffer(swapchain.Get(), bb_idx, IID_PPV_ARGS(&backbuffer));
        if (FAILED(hr) || !backbuffer) {
            fatal_error  = true;
            fatal_reason = "xlup_swapchain_get_buffer failed";
            break;
        }

        transition_state(cmd_list.Get(), fs.hudless.Get(), fs.st_hudless, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_RESOURCE_STATES bb_state = D3D12_RESOURCE_STATE_PRESENT;
        transition_state(cmd_list.Get(), backbuffer.Get(), bb_state, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd_list->CopyResource(backbuffer.Get(), fs.hudless.Get());

        // Optional once-per-second PNG capture readback from hudless.
        const bool do_capture = !opt.capture_dir.empty() && readback_buf && (elapsed_s >= next_capture);
        if (do_capture) {
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource        = fs.hudless.Get();
            src_loc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src_loc.SubresourceIndex = 0;

            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource       = readback_buf.Get();
            dst_loc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_loc.PlacedFootprint = capture_fp;
            cmd_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
            next_capture += 1.0;
        }

        transition_state(cmd_list.Get(), backbuffer.Get(), bb_state, D3D12_RESOURCE_STATE_PRESENT);

        // Pass 5: Tag resources globally for DLSS Frame Generation (ProgrammingGuideDLSS_G.md §5.2).
        // States match their states when Present() executes; lifetime is valid_until_present (no extra VRAM copy).
        xlup_fg_inputs fg_in{};
        fg_in.hudless_color     = fs.hudless.Get();
        fg_in.hudless_state     = fs.st_hudless;
        fg_in.hudless_lifecycle = xlup_resource_lifecycle::valid_until_present;
        fg_in.depth             = fs.depth.Get();
        fg_in.depth_state       = fs.st_depth;
        fg_in.depth_lifecycle   = xlup_resource_lifecycle::valid_until_present;
        fg_in.motion_vectors    = fs.mvec.Get();
        fg_in.mvec_state        = fs.st_mvec;
        fg_in.mvec_lifecycle    = xlup_resource_lifecycle::valid_until_present;
        xlup_tag_for_frame_generation(cmd_list.Get(), fg_in);

        hr = cmd_list->Close();
        if (FAILED(hr)) {
            fatal_error  = true;
            fatal_reason = "Command list Close failed";
            break;
        }

        // Submit GPU work with Reflex/PCL markers.
        xlup_marker_render_submit_start();
        ID3D12CommandList* lists[1] = {cmd_list.Get()};
        queue->ExecuteCommandLists(1, lists);
        xlup_marker_render_submit_end();

        fs.fence_val = ++fence_counter;
        queue->Signal(fence.Get(), fs.fence_val);

        // Present via xlup_present() with explicit present markers (ProgrammingGuideDLSS_G.md §8.0).
        xlup_marker_present_start();
        hr = xlup_present(swapchain.Get(), 0, tearing_supported ? DXGI_PRESENT_ALLOW_TEARING : 0u);
        xlup_marker_present_end();

        // Release backbuffer reference promptly each frame.
        backbuffer.Reset();

        if (FAILED(hr)) {
            char buf[128];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "xlup_present failed: 0x%08lx", static_cast<long>(hr));
            fatal_error  = true;
            fatal_reason = buf;
            break;
        }

        // Complete PNG capture after GPU copy finishes.
        if (do_capture) {
            if (wait_fence(fs.fence_val)) {
                void* mapped = nullptr;
                D3D12_RANGE read_range{0, static_cast<SIZE_T>(capture_fp.Footprint.RowPitch) * opt.height};
                if (SUCCEEDED(readback_buf->Map(0, &read_range, &mapped))) {
                    wchar_t png_path[MAX_PATH];
                    _snwprintf_s(png_path, _countof(png_path), _TRUNCATE, L"%s\\frame_%04u.png",
                                 opt.capture_dir.c_str(), ++capture_idx);
                    if (!write_png_rgba8(png_path, opt.width, opt.height,
                                         static_cast<const uint8_t*>(mapped), capture_fp.Footprint.RowPitch)) {
                        fprintf(stderr, "xlup_test: warning: failed to write '%ls'\n", png_path);
                    }
                    D3D12_RANGE no_write{0, 0};
                    readback_buf->Unmap(0, &no_write);
                }
            }
        }

        // Save matrices for next frame's motion vectors.
        prev_vp_unjittered = curr_vp_unjittered;
        for (uint32_t c = 0; c < kNumCubes; ++c) {
            prev_cube_models[c] = curr_cube_models[c];
        }
        ++frame_idx;
    }

    // 15. Idle GPU, collect final stats, and shut down in exact order (ProgrammingGuideManualHooking.md §3.0).
    const uint64_t final_fence = ++fence_counter;
    queue->Signal(fence.Get(), final_fence);
    wait_fence(final_fence);

    xlup_stats stats{};
    xlup_get_stats(&stats);

    xlup_guard.active = false;
    xlup_swapchain_destroying();
    swapchain.Reset();
    xlup_shutdown();

    for (auto& fs : slots) {
        if (fs.cb_upload && fs.cb_mapped) {
            fs.cb_upload->Unmap(0, nullptr);
            fs.cb_mapped = nullptr;
        }
    }
    CloseHandle(fence_event);
    DestroyWindow(hwnd);
    if (SUCCEEDED(com_hr)) CoUninitialize();

    // 16. Compute frame-time statistics and print summary.
    double avg_ms = 0.0, p99_ms = 0.0;
    if (!frame_times_ms.empty()) {
        double sum = 0.0;
        for (double v : frame_times_ms) sum += v;
        avg_ms = sum / static_cast<double>(frame_times_ms.size());
        std::sort(frame_times_ms.begin(), frame_times_ms.end());
        size_t p99_idx = static_cast<size_t>(std::ceil(0.99 * static_cast<double>(frame_times_ms.size()))) - 1;
        if (p99_idx >= frame_times_ms.size()) p99_idx = frame_times_ms.size() - 1;
        p99_ms = frame_times_ms[p99_idx];
    }

    printf("\n=== xlup_test summary ===\n");
    printf("Signature verified : %s\n", stats.signature_verified ? "yes" : "no");
    printf("Features:\n");
    printf("  DLSS-SR : available=%s enabled=%s sl=%s ngx=%s (%s)\n",
           stats.dlss_sr.available ? "yes" : "no", stats.dlss_sr.enabled ? "yes" : "no",
           stats.dlss_sr.sl_ver[0] ? stats.dlss_sr.sl_ver : "-",
           stats.dlss_sr.ngx_ver[0] ? stats.dlss_sr.ngx_ver : "-", stats.dlss_sr.reason);
    printf("  DLSS-FG : available=%s enabled=%s hooked=%s status=0x%x maxGen=%u vsync=%s (%s)\n",
           stats.dlss_fg.available ? "yes" : "no", stats.dlss_fg.enabled ? "yes" : "no",
           stats.fg_swapchain_hooked ? "yes" : "no", stats.fg_status,
           stats.fg_max_generated_frames, stats.fg_vsync_supported ? "yes" : "no", stats.dlss_fg.reason);
    printf("  Reflex  : available=%s enabled=%s lowLatencyAvail=%s (%s)\n",
           stats.reflex.available ? "yes" : "no", stats.reflex.enabled ? "yes" : "no",
           stats.reflex_low_latency_available ? "yes" : "no", stats.reflex.reason);
    printf("  PCL     : available=%s enabled=%s pingMsg=0x%x (%s)\n",
           stats.pcl.available ? "yes" : "no", stats.pcl.enabled ? "yes" : "no",
           stats.pcl_stats_window_message, stats.pcl.reason);
    printf("Frames:\n");
    printf("  App frames rendered        : %llu\n", static_cast<unsigned long long>(frame_idx));
    printf("  DLSS-SR evaluations        : %llu (est VRAM %.1f MiB)\n",
           static_cast<unsigned long long>(stats.dlss_eval_count),
           static_cast<double>(stats.dlss_estimated_vram_bytes) / (1024.0 * 1024.0));
    printf("  Real frames presented      : %llu\n", static_cast<unsigned long long>(stats.real_frames_presented));
    printf("  Generated frames presented : %llu\n", static_cast<unsigned long long>(stats.generated_frames_presented));
    printf("  Total frames presented     : %llu\n", static_cast<unsigned long long>(stats.total_frames_presented));
    printf("Timing:\n");
    printf("  App frame time avg / p99   : %.3f ms / %.3f ms (%.1f app FPS)\n",
           avg_ms, p99_ms, (avg_ms > 0.0) ? (1000.0 / avg_ms) : 0.0);
    if (stats.reflex_latency_report_valid) {
        printf("  Reflex report (us)         : sim=%llu submit=%llu present=%llu gpuActive=%u gpuFrame=%u pcLat=%llu\n",
               static_cast<unsigned long long>(stats.reflex_sim_us),
               static_cast<unsigned long long>(stats.reflex_render_submit_us),
               static_cast<unsigned long long>(stats.reflex_present_us),
               stats.reflex_gpu_active_us, stats.reflex_gpu_frame_us,
               static_cast<unsigned long long>(stats.reflex_total_pc_latency_us));
    }
    if (!opt.capture_dir.empty()) {
        printf("Captures written             : %u PNGs in '%ls'\n", capture_idx, opt.capture_dir.c_str());
    }
    if (stats.total_errors > 0 || stats.last_error[0] || stats.last_sl_log_error[0]) {
        printf("Errors                       : %llu | last='%s' | sl_log='%s'\n",
               static_cast<unsigned long long>(stats.total_errors), stats.last_error, stats.last_sl_log_error);
    }

    if (fatal_error) {
        fprintf(stderr, "xlup_test: FAILED: %s\n", fatal_reason.c_str());
        return 1;
    }
    if (frame_idx == 0) {
        fprintf(stderr, "xlup_test: FAILED: rendered 0 frames\n");
        return 1;
    }
    if (stats.fg_status != 0) {
        fprintf(stderr, "xlup_test: FAILED: DLSS-G reported runtime status error 0x%x\n", stats.fg_status);
        return 1;
    }
    if (FAILED(stats.fg_last_api_error_hr)) {
        fprintf(stderr, "xlup_test: FAILED: DLSS-G async Present API error 0x%08lx\n",
                static_cast<long>(stats.fg_last_api_error_hr));
        return 1;
    }
    return 0;
}
