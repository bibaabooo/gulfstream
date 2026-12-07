// xlup: NVIDIA Streamline (DLSS SR, DLSS-G, Reflex, PCL) manual-hooking implementation.
//
// Threading model (summarized from Streamline headers & ProgrammingGuideManualHooking.md):
//   - Main / Render / Present thread (NOT thread-safe):
//       xlup_init, xlup_shutdown, xlup_create_command_queue, xlup_create_swapchain_for_hwnd,
//       xlup_swapchain_created/resizing/resized/destroying, xlup_swapchain_*, xlup_present*,
//       xlup_upscale, xlup_set_frame_generation, xlup_set_frame_generation_loaded,
//       xlup_clear_frame_generation_tags, xlup_set_reflex_mode, xlup_optimal_render_size.
//   - Simulation / Main thread:
//       xlup_frame_begin (calls slGetNewFrameToken + slReflexSleep).
//   - Any thread (thread-safe):
//       xlup_set_marker, xlup_handle_window_message, xlup_set_constants, xlup_get_stats,
//       xlup_jitter_phase_count, xlup_jitter_offset.
//   - Recording thread (thread-safe per distinct command list):
//       xlup_tag_for_frame_generation.
//
// Zero per-frame heap allocations: all Streamline inputs, tags, and error-dedup state live in
// fixed-size stack arrays or static storage.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define XLUP_EXPORTS

#include "xlup.h"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Streamline SDK headers are isolated strictly to this translation unit.
// Disable harmless MSVC /W4 warnings triggered inside third-party Streamline headers.
#pragma warning(push)
#pragma warning(disable : 4005 4100 4189 4201 4458 4996)
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_helpers.h>
#include <sl_hooks.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>
#pragma warning(pop)

namespace {

// -------------------------------------------------------------------------------------------------
// Fixed-size, zero-allocation error deduplication and logging
// -------------------------------------------------------------------------------------------------

enum ErrorSite : uint32_t {
    kSiteInit = 1,
    kSiteSetD3DDevice,
    kSiteUpgradeDevice,
    kSiteUpgradeFactory,
    kSiteUpgradeSwapChain,
    kSiteGetNativeSwapChain,
    kSiteGetNativeQueue,
    kSiteFrameToken,
    kSiteReflexSleep,
    kSiteReflexSetOptions,
    kSiteReflexGetState,
    kSitePCLSetMarker,
    kSitePCLGetState,
    kSiteSetConstants,
    kSiteDLSSOptimal,
    kSiteDLSSSetOptions,
    kSiteDLSSGetState,
    kSiteDLSSEval,
    kSiteDLSSGSetOptions,
    kSiteDLSSGGetState,
    kSiteDLSSGStatus,
    kSiteDLSSGSetLoaded,
    kSiteTagFG,
    kSiteClearTags,
    kSiteFreeDLSS,
    kSiteFreeDLSSG,
    kSiteShutdown,
};

constexpr size_t kDedupSlots = 64;

struct DedupEntry {
    uint32_t site   = 0;
    int32_t  code   = 0;
    bool     used   = false;
};

// Dynamically loaded core Streamline API function pointers (ProgrammingGuideManualHooking.md §1.1 & §4.1).
// We do NOT link sl.interposer.lib so the host retains direct native d3d12.lib / dxgi.lib imports.
struct CoreSLFunctions {
    PFun_slInit*                   Init                   = nullptr;
    PFun_slShutdown*               Shutdown               = nullptr;
    PFun_slIsFeatureSupported*     IsFeatureSupported     = nullptr;
    PFun_slIsFeatureLoaded*        IsFeatureLoaded        = nullptr;
    PFun_slSetFeatureLoaded*       SetFeatureLoaded       = nullptr;
    PFun_slEvaluateFeature*        EvaluateFeature        = nullptr;
    PFun_slAllocateResources*      AllocateResources      = nullptr;
    PFun_slFreeResources*          FreeResources          = nullptr;
    PFun_slSetTagForFrame*         SetTagForFrame         = nullptr;
    PFun_slSetConstants*           SetConstants           = nullptr;
    PFun_slGetFeatureRequirements* GetFeatureRequirements = nullptr;
    PFun_slGetFeatureVersion*      GetFeatureVersion      = nullptr;
    PFun_slUpgradeInterface*       UpgradeInterface       = nullptr;
    PFun_slGetNativeInterface*     GetNativeInterface     = nullptr;
    PFun_slGetFeatureFunction*     GetFeatureFunction     = nullptr;
    PFun_slGetNewFrameToken*       GetNewFrameToken       = nullptr;
    PFun_slSetD3DDevice*           SetD3DDevice           = nullptr;
};

// Feature-specific function pointers resolved via slGetFeatureFunction after slSetD3DDevice().
struct FeatureSLFunctions {
    PFun_slDLSSGetOptimalSettings* dlssGetOptimalSettings = nullptr;
    PFun_slDLSSGetState*           dlssGetState           = nullptr;
    PFun_slDLSSSetOptions*         dlssSetOptions         = nullptr;

    PFun_slDLSSGGetState*          dlssgGetState          = nullptr;
    PFun_slDLSSGSetOptions*        dlssgSetOptions        = nullptr;

    PFun_slReflexGetState*         reflexGetState         = nullptr;
    PFun_slReflexSleep*            reflexSleep            = nullptr;
    PFun_slReflexSetOptions*       reflexSetOptions       = nullptr;

    PFun_slPCLGetState*            pclGetState            = nullptr;
    PFun_slPCLSetMarker*           pclSetMarker           = nullptr;
    PFun_slPCLSetOptions*          pclSetOptions          = nullptr;
};

struct ModuleState {
    bool initialized        = false;
    bool signature_verified = false;
    HMODULE interposer_dll  = nullptr;

    CoreSLFunctions    sl = {};
    FeatureSLFunctions fn = {};

    xlup_log_fn log_cb = nullptr;
    bool verbose_log   = false;

    // Native interfaces provided by the host (non-owning unless explicitly AddRef'd).
    ID3D12Device*       native_device    = nullptr;
    ID3D12CommandQueue* native_queue     = nullptr;
    IDXGISwapChain*     native_swapchain = nullptr;

    // Streamline proxy interfaces (owned by xlup, released on shutdown/swapchain destruction).
    ID3D12Device*       proxy_device     = nullptr;
    ID3D12CommandQueue* proxy_queue      = nullptr;
    IDXGISwapChain*     proxy_swapchain  = nullptr;
    IDXGISwapChain3*    proxy_swapchain3 = nullptr;
    bool                fg_swapchain_hooked = false;

    // Cached swap-chain properties.
    uint32_t    sc_width        = 0;
    uint32_t    sc_height       = 0;
    uint32_t    sc_buffer_count = 0;
    DXGI_FORMAT sc_format       = DXGI_FORMAT_UNKNOWN;
    bool        sc_resizing     = false;

    // Feature states.
    xlup_feature_status st_dlss  = {};
    xlup_feature_status st_dlssg = {};
    xlup_feature_status st_reflex = {};
    xlup_feature_status st_pcl    = {};

    // Per-frame state.
    // Per ProgrammingGuideDLSS_G.md §0.0: "Tag buffers with unique id 0".
    sl::ViewportHandle viewport{0u};
    sl::FrameToken*    current_token        = nullptr;
    uint64_t           current_host_frame   = UINT64_MAX;
    uint32_t           current_sl_frame_id  = 0;
    uint64_t           constants_set_frame  = UINT64_MAX;
    bool               present_start_marked = false;

    // Cached options to avoid redundant driver/plugin work when unchanged.
    bool             dlss_opts_valid     = false;
    sl::DLSSOptions  dlss_opts_cached    = {};
    bool             reflex_opts_valid   = false;
    sl::ReflexMode   reflex_mode_cached  = sl::ReflexMode::eOff;
    uint32_t         reflex_limit_cached = 0;

    // DLSS-G desired/active state.
    bool fg_desired              = false;
    bool fg_wanted_before_resize = false;
    bool fg_active               = false;
    bool fg_tags_active          = false;

    // Telemetry / counters (written on render/present thread or atomically; read under stats_lock).
    SRWLOCK  stats_lock = SRWLOCK_INIT;
    uint64_t dlss_estimated_vram_bytes  = 0;
    uint64_t dlss_eval_count            = 0;
    uint32_t fg_status                  = 0;
    uint32_t fg_min_width_or_height     = 0;
    uint32_t fg_max_generated_frames    = 0;
    bool     fg_vsync_supported         = false;
    bool     fg_dynamic_mfg_supported   = false;
    uint64_t real_frames_presented      = 0;
    uint64_t generated_frames_presented = 0;
    uint64_t total_frames_presented     = 0;
    std::atomic<LONG> fg_last_api_error_hr{S_OK};

    bool     reflex_low_latency_available   = false;
    bool     reflex_latency_report_valid    = false;
    bool     reflex_flash_driver_controlled = false;
    uint32_t pcl_stats_window_message       = 0;
    uint64_t reflex_sim_us                  = 0;
    uint64_t reflex_render_submit_us        = 0;
    uint64_t reflex_present_us              = 0;
    uint64_t reflex_driver_us               = 0;
    uint64_t reflex_os_queue_us             = 0;
    uint32_t reflex_gpu_active_us           = 0;
    uint32_t reflex_gpu_frame_us            = 0;
    uint64_t reflex_total_pc_latency_us     = 0;

    // Error deduplication & last error strings.
    SRWLOCK              err_lock = SRWLOCK_INIT;
    DedupEntry           dedup[kDedupSlots] = {};
    std::atomic<uint64_t> total_errors{0};
    char                 last_error[256]        = {};
    char                 last_sl_log_error[256] = {};
};

ModuleState g;

void copy_str(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy_s(dst, dst_size, src, _TRUNCATE);
}

void emit_log(int level, const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    va_end(args);

    if (g.log_cb) {
        g.log_cb(level, buf);
    } else if (level >= 1 || g.verbose_log) {
        char line[560];
        const char* tag = (level >= 2) ? "[xlup][ERR] " : (level == 1 ? "[xlup][WRN] " : "[xlup][INF] ");
        _snprintf_s(line, sizeof(line), _TRUNCATE, "%s%s\n", tag, buf);
        OutputDebugStringA(line);
    }
}

void record_last_error(const char* msg) {
    AcquireSRWLockExclusive(&g.err_lock);
    copy_str(g.last_error, sizeof(g.last_error), msg);
    ReleaseSRWLockExclusive(&g.err_lock);
}

// Logs an error at most once per distinct (site, code) pair with zero heap allocations.
bool check_sl(sl::Result res, ErrorSite site, const char* what) {
    if (res == sl::Result::eOk) {
        return true;
    }
    g.total_errors.fetch_add(1, std::memory_order_relaxed);
    const int32_t code = static_cast<int32_t>(res);

    bool already_logged = false;
    AcquireSRWLockExclusive(&g.err_lock);
    const uint32_t hash = (static_cast<uint32_t>(site) * 2654435761u) ^ static_cast<uint32_t>(code);
    for (size_t i = 0; i < kDedupSlots; ++i) {
        DedupEntry& e = g.dedup[(hash + i) % kDedupSlots];
        if (!e.used) {
            e.used = true;
            e.site = static_cast<uint32_t>(site);
            e.code = code;
            break;
        }
        if (e.site == static_cast<uint32_t>(site) && e.code == code) {
            already_logged = true;
            break;
        }
    }
    char msg[256];
    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "%s failed: %s (%d)", what, sl::getResultAsStr(res), code);
    copy_str(g.last_error, sizeof(g.last_error), msg);
    ReleaseSRWLockExclusive(&g.err_lock);

    if (!already_logged) {
        emit_log(2, "%s", msg);
    }
    return false;
}

// Streamline log callback (ProgrammingGuide.md §2.2.2.2 & §2.2.4).
// Invoked synchronously on SL threads; must be fast and non-blocking.
void sl_log_callback(sl::LogType type, const char* msg) {
    if (!msg) return;
    int level = 0;
    if (type == sl::LogType::eWarn) {
        level = 1;
    } else if (type == sl::LogType::eError) {
        level = 2;
        AcquireSRWLockExclusive(&g.err_lock);
        copy_str(g.last_sl_log_error, sizeof(g.last_sl_log_error), msg);
        ReleaseSRWLockExclusive(&g.err_lock);
    }
    if (level >= 1 || g.verbose_log) {
        // Trim trailing newlines for clean single-line log delivery.
        char trimmed[512];
        copy_str(trimmed, sizeof(trimmed), msg);
        size_t len = strlen(trimmed);
        while (len > 0 && (trimmed[len - 1] == '\n' || trimmed[len - 1] == '\r')) {
            trimmed[--len] = '\0';
        }
        emit_log(level, "[SL] %s", trimmed);
    }
}

// DLSS-G async Present API error callback (ProgrammingGuideDLSS_G.md §6.7).
// Runs on Streamline's Present thread: store error atomically and return immediately.
void sl_dlssg_api_error_callback(const sl::APIError& err) {
    g.fg_last_api_error_hr.store(static_cast<LONG>(err.hres), std::memory_order_relaxed);
}

const char* describe_support_result(sl::Result r) {
    switch (r) {
    case sl::Result::eOk:
        return "OK";
    case sl::Result::eErrorOSOutOfDate:
        return "OS version out of date (DLSS-G requires Windows 10 20H1 / build 19041+)";
    case sl::Result::eErrorDriverOutOfDate:
        return "NVIDIA display driver out of date";
    case sl::Result::eErrorOSDisabledHWS:
        return "Hardware-accelerated GPU Scheduling (HWS) is disabled in Windows";
    case sl::Result::eErrorNoSupportedAdapterFound:
        return "No supported GPU adapter found";
    case sl::Result::eErrorAdapterNotSupported:
        return "Selected GPU adapter does not support this feature";
    case sl::Result::eErrorFeatureMissing:
        return "Feature plugin DLL not found or not requested";
    case sl::Result::eErrorFeatureNotSupported:
        return "Feature not supported on this platform/configuration";
    case sl::Result::eErrorFeatureFailedToLoad:
        return "Feature plugin DLL failed to load (check signature / dependencies)";
    case sl::Result::eErrorFeatureMissingDependency:
        return "Feature missing a required dependency plugin";
    case sl::Result::eErrorMissingOrInvalidAPI:
        return "Rendering API (D3D12) not supported by this feature";
    case sl::Result::eErrorNGXFailed:
        return "NGX runtime initialization failed";
    default:
        return sl::getResultAsStr(r);
    }
}

sl::DLSSMode to_sl_dlss_mode(xlup_quality q) {
    switch (q) {
    case xlup_quality::off:               return sl::DLSSMode::eOff;
    case xlup_quality::ultra_performance: return sl::DLSSMode::eUltraPerformance;
    case xlup_quality::performance:       return sl::DLSSMode::eMaxPerformance;
    case xlup_quality::balanced:          return sl::DLSSMode::eBalanced;
    case xlup_quality::quality:           return sl::DLSSMode::eMaxQuality;
    case xlup_quality::ultra_quality:     return sl::DLSSMode::eUltraQuality;
    case xlup_quality::dlaa:              return sl::DLSSMode::eDLAA;
    default:                              return sl::DLSSMode::eOff;
    }
}

sl::ReflexMode to_sl_reflex_mode(xlup_reflex_mode m) {
    switch (m) {
    case xlup_reflex_mode::off:               return sl::ReflexMode::eOff;
    case xlup_reflex_mode::low_latency:       return sl::ReflexMode::eLowLatency;
    case xlup_reflex_mode::low_latency_boost: return sl::ReflexMode::eLowLatencyWithBoost;
    default:                                  return sl::ReflexMode::eOff;
    }
}

sl::ResourceLifecycle to_sl_lifecycle(xlup_resource_lifecycle l) {
    switch (l) {
    case xlup_resource_lifecycle::valid_until_present:  return sl::ResourceLifecycle::eValidUntilPresent;
    case xlup_resource_lifecycle::valid_until_evaluate: return sl::ResourceLifecycle::eValidUntilEvaluate;
    case xlup_resource_lifecycle::only_valid_now:       return sl::ResourceLifecycle::eOnlyValidNow;
    default:                                            return sl::ResourceLifecycle::eValidUntilPresent;
    }
}

sl::PCLMarker to_sl_marker(xlup_marker m) {
    switch (m) {
    case xlup_marker::simulation_start:                return sl::PCLMarker::eSimulationStart;
    case xlup_marker::simulation_end:                  return sl::PCLMarker::eSimulationEnd;
    case xlup_marker::render_submit_start:             return sl::PCLMarker::eRenderSubmitStart;
    case xlup_marker::render_submit_end:               return sl::PCLMarker::eRenderSubmitEnd;
    case xlup_marker::present_start:                   return sl::PCLMarker::ePresentStart;
    case xlup_marker::present_end:                     return sl::PCLMarker::ePresentEnd;
    case xlup_marker::out_of_band_render_submit_start: return sl::PCLMarker::eOutOfBandRenderSubmitStart;
    case xlup_marker::out_of_band_render_submit_end:   return sl::PCLMarker::eOutOfBandRenderSubmitEnd;
    case xlup_marker::out_of_band_present_start:       return sl::PCLMarker::eOutOfBandPresentStart;
    case xlup_marker::out_of_band_present_end:         return sl::PCLMarker::eOutOfBandPresentEnd;
    case xlup_marker::pc_latency_ping:                 return sl::PCLMarker::ePCLatencyPing;
    case xlup_marker::trigger_flash:                   return sl::PCLMarker::eTriggerFlash;
    default:                                           return sl::PCLMarker::eSimulationStart;
    }
}

sl::float4x4 to_sl_mat(const float m[16]) {
    sl::float4x4 out;
    out[0] = sl::float4(m[0],  m[1],  m[2],  m[3]);
    out[1] = sl::float4(m[4],  m[5],  m[6],  m[7]);
    out[2] = sl::float4(m[8],  m[9],  m[10], m[11]);
    out[3] = sl::float4(m[12], m[13], m[14], m[15]);
    return out;
}

bool is_zero_mat(const float m[16]) {
    for (int i = 0; i < 16; ++i) {
        if (m[i] != 0.0f) return false;
    }
    return true;
}

sl::Extent to_sl_extent(const xlup_extent& e) {
    sl::Extent out{};
    out.top    = e.top;
    out.left   = e.left;
    out.width  = e.width;
    out.height = e.height;
    return out;
}

// Resolves the absolute directory for Streamline DLLs (falls back to executable directory).
bool resolve_streamline_dir(const wchar_t* dir_in, wchar_t out_dir[MAX_PATH]) {
    if (dir_in && dir_in[0] != L'\0') {
        DWORD n = GetFullPathNameW(dir_in, MAX_PATH, out_dir, nullptr);
        if (n == 0 || n >= MAX_PATH) return false;
    } else {
        DWORD n = GetModuleFileNameW(nullptr, out_dir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        wchar_t* slash = wcsrchr(out_dir, L'\\');
        wchar_t* fslash = wcsrchr(out_dir, L'/');
        if (fslash && (!slash || fslash > slash)) slash = fslash;
        if (slash) *slash = L'\0';
    }
    // Strip trailing slash unless root like "C:\".
    size_t len = wcslen(out_dir);
    while (len > 3 && (out_dir[len - 1] == L'\\' || out_dir[len - 1] == L'/')) {
        out_dir[--len] = L'\0';
    }
    return true;
}

template <typename Fn>
bool load_proc(HMODULE mod, const char* name, Fn*& out) {
    out = reinterpret_cast<Fn*>(GetProcAddress(mod, name));
    if (!out) {
        emit_log(2, "Missing export '%s' in sl.interposer.dll", name);
        return false;
    }
    return true;
}

bool load_core_sl_exports(HMODULE mod, CoreSLFunctions& f) {
    return load_proc(mod, "slInit", f.Init) &&
           load_proc(mod, "slShutdown", f.Shutdown) &&
           load_proc(mod, "slIsFeatureSupported", f.IsFeatureSupported) &&
           load_proc(mod, "slIsFeatureLoaded", f.IsFeatureLoaded) &&
           load_proc(mod, "slSetFeatureLoaded", f.SetFeatureLoaded) &&
           load_proc(mod, "slEvaluateFeature", f.EvaluateFeature) &&
           load_proc(mod, "slAllocateResources", f.AllocateResources) &&
           load_proc(mod, "slFreeResources", f.FreeResources) &&
           load_proc(mod, "slSetTagForFrame", f.SetTagForFrame) &&
           load_proc(mod, "slSetConstants", f.SetConstants) &&
           load_proc(mod, "slGetFeatureRequirements", f.GetFeatureRequirements) &&
           load_proc(mod, "slGetFeatureVersion", f.GetFeatureVersion) &&
           load_proc(mod, "slUpgradeInterface", f.UpgradeInterface) &&
           load_proc(mod, "slGetNativeInterface", f.GetNativeInterface) &&
           load_proc(mod, "slGetFeatureFunction", f.GetFeatureFunction) &&
           load_proc(mod, "slGetNewFrameToken", f.GetNewFrameToken) &&
           load_proc(mod, "slSetD3DDevice", f.SetD3DDevice);
}

template <typename Fn>
bool load_feature_fn(sl::Feature feat, const char* name, Fn*& out) {
    void* ptr = nullptr;
    sl::Result r = g.sl.GetFeatureFunction(feat, name, ptr);
    if (r != sl::Result::eOk || !ptr) {
        emit_log(2, "slGetFeatureFunction(%s, %s) failed: %s", sl::getFeatureAsStr(feat), name,
                 sl::getResultAsStr(r));
        out = nullptr;
        return false;
    }
    out = reinterpret_cast<Fn*>(ptr);
    return true;
}

void query_feature_version(sl::Feature feat, xlup_feature_status& st) {
    sl::FeatureVersion ver{};
    if (g.sl.GetFeatureVersion(feat, ver) == sl::Result::eOk) {
        _snprintf_s(st.sl_ver, sizeof(st.sl_ver), _TRUNCATE, "%u.%u.%u",
                    ver.versionSL.major, ver.versionSL.minor, ver.versionSL.build);
        if (ver.versionNGX) {
            _snprintf_s(st.ngx_ver, sizeof(st.ngx_ver), _TRUNCATE, "%u.%u.%u",
                        ver.versionNGX.major, ver.versionNGX.minor, ver.versionNGX.build);
        }
    }
}

void probe_feature_support(sl::Feature feat, const sl::AdapterInfo& adapter_info,
                           xlup_feature_status& st, bool post_device) {
    if (!st.requested) {
        copy_str(st.reason, sizeof(st.reason), "Not requested");
        return;
    }
    sl::Result r = g.sl.IsFeatureSupported(feat, adapter_info);
    st.result_code = static_cast<int32_t>(r);
    if (r == sl::Result::eOk) {
        if (!post_device) {
            st.supported = true;
        } else {
            st.available = true;
        }
        copy_str(st.reason, sizeof(st.reason), "OK");
        query_feature_version(feat, st);
    } else {
        if (post_device) {
            st.available = false;
        } else {
            st.supported = false;
        }
        // Check feature requirements for extra driver/OS version diagnostics if applicable.
        sl::FeatureRequirements req{};
        if (g.sl.GetFeatureRequirements(feat, req) == sl::Result::eOk) {
            if (r == sl::Result::eErrorDriverOutOfDate) {
                _snprintf_s(st.reason, sizeof(st.reason), _TRUNCATE,
                            "Driver %u.%u.%u out of date (need %u.%u.%u)",
                            req.driverVersionDetected.major, req.driverVersionDetected.minor,
                            req.driverVersionDetected.build, req.driverVersionRequired.major,
                            req.driverVersionRequired.minor, req.driverVersionRequired.build);
                return;
            }
            if (r == sl::Result::eErrorOSOutOfDate) {
                _snprintf_s(st.reason, sizeof(st.reason), _TRUNCATE,
                            "OS %u.%u.%u out of date (need %u.%u.%u)",
                            req.osVersionDetected.major, req.osVersionDetected.minor,
                            req.osVersionDetected.build, req.osVersionRequired.major,
                            req.osVersionRequired.minor, req.osVersionRequired.build);
                return;
            }
        }
        copy_str(st.reason, sizeof(st.reason), describe_support_result(r));
    }
}

void release_proxy_swapchain() {
    if (g.proxy_swapchain3) {
        g.proxy_swapchain3->Release();
        g.proxy_swapchain3 = nullptr;
    }
    if (g.proxy_swapchain) {
        g.proxy_swapchain->Release();
        g.proxy_swapchain = nullptr;
    }
    g.native_swapchain    = nullptr;
    g.fg_swapchain_hooked = false;
}

void cache_swapchain_desc(IDXGISwapChain* sc) {
    if (!sc) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(sc->GetDesc(&desc))) {
        g.sc_width        = desc.BufferDesc.Width;
        g.sc_height       = desc.BufferDesc.Height;
        g.sc_buffer_count = desc.BufferCount;
        g.sc_format       = desc.BufferDesc.Format;
    }
}

bool apply_dlssg_options(bool on) {
    if (!g.initialized || !g.st_dlssg.available || !g.fn.dlssgSetOptions) {
        return false;
    }
    if (on) {
        // Per ProgrammingGuideDLSS_G.md §17.0: disable DLSS-G if backbuffer is smaller than minWidthOrHeight.
        if (g.fg_min_width_or_height > 0 && g.sc_width > 0 && g.sc_height > 0 &&
            (g.sc_width < g.fg_min_width_or_height || g.sc_height < g.fg_min_width_or_height)) {
            emit_log(1, "DLSS-G disabled: backbuffer %ux%u below minWidthOrHeight %u",
                     g.sc_width, g.sc_height, g.fg_min_width_or_height);
            on = false;
        }
        if (!g.fg_swapchain_hooked) {
            emit_log(1, "DLSS-G cannot enable: swapchain was not created via xlup_create_swapchain_for_hwnd()");
            on = false;
        }
    }

    sl::DLSSGOptions opts{};
    opts.mode                = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    opts.numFramesToGenerate = 1;  // 2x frame generation: one generated frame between real frames.
    // Per ProgrammingGuideDLSS_G.md §6.4: retain resources when off to avoid reallocation stutters.
    opts.flags               = sl::DLSSGFlags::eRetainResourcesWhenOff;
    opts.onErrorCallback     = &sl_dlssg_api_error_callback;

    sl::Result r = g.fn.dlssgSetOptions(g.viewport, opts);
    if (!check_sl(r, kSiteDLSSGSetOptions, "slDLSSGSetOptions")) {
        g.fg_active       = false;
        g.st_dlssg.enabled = false;
        return false;
    }
    g.fg_active        = on;
    g.st_dlssg.enabled = on;
    return true;
}

void poll_post_present_state() {
    // 1. Poll DLSS-G state (ProgrammingGuideDLSS_G.md §13.0 & §14.3).
    // IMPORTANT: pass nullptr for options so eRequestVRAMEstimate is NOT triggered per frame.
    if (g.st_dlssg.available && g.fg_swapchain_hooked && g.fn.dlssgGetState) {
        sl::DLSSGState state{};
        sl::Result r = g.fn.dlssgGetState(g.viewport, state, nullptr);
        if (check_sl(r, kSiteDLSSGGetState, "slDLSSGGetState")) {
            const uint32_t presented = state.numFramesActuallyPresented;
            const uint64_t real_inc  = 1;
            const uint64_t total_inc = (presented > 0) ? static_cast<uint64_t>(presented) : 1ull;
            const uint64_t gen_inc   = (total_inc > real_inc) ? (total_inc - real_inc) : 0ull;

            AcquireSRWLockExclusive(&g.stats_lock);
            g.fg_status                = static_cast<uint32_t>(state.status);
            g.fg_min_width_or_height   = state.minWidthOrHeight;
            g.fg_max_generated_frames  = state.numFramesToGenerateMax;
            g.fg_vsync_supported       = (state.bIsVsyncSupportAvailable == sl::Boolean::eTrue);
            g.fg_dynamic_mfg_supported = (state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
            g.real_frames_presented      += real_inc;
            g.total_frames_presented     += total_inc;
            g.generated_frames_presented += gen_inc;
            ReleaseSRWLockExclusive(&g.stats_lock);

            // Per ProgrammingGuideDLSS_G.md §14.3: if runtime status != eOk while active, disable DLSS-G.
            if (g.fg_active && state.status != sl::DLSSGStatus::eOk) {
                char msg[192];
                _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                            "DLSS-G runtime status error 0x%x; disabling Frame Generation",
                            static_cast<uint32_t>(state.status));
                emit_log(2, "%s", msg);
                record_last_error(msg);
                g.fg_desired = false;
                apply_dlssg_options(false);
            }
        }
    } else {
        AcquireSRWLockExclusive(&g.stats_lock);
        g.real_frames_presented  += 1;
        g.total_frames_presented += 1;
        ReleaseSRWLockExclusive(&g.stats_lock);
    }

    // 2. Poll Reflex latency report periodically (every 16 frames to keep present overhead near zero).
    if (g.st_reflex.available && g.fn.reflexGetState && ((g.real_frames_presented & 15u) == 0)) {
        sl::ReflexState rstate{};
        if (g.fn.reflexGetState(rstate) == sl::Result::eOk) {
            AcquireSRWLockExclusive(&g.stats_lock);
            g.reflex_low_latency_available   = rstate.lowLatencyAvailable;
            g.reflex_latency_report_valid    = rstate.latencyReportAvailable;
            g.reflex_flash_driver_controlled = rstate.flashIndicatorDriverControlled;
            if (rstate.statsWindowMessage != 0 && g.pcl_stats_window_message == 0) {
                g.pcl_stats_window_message = rstate.statsWindowMessage;
            }
            if (rstate.latencyReportAvailable) {
                // Index kReflexFrameReportCount - 1 holds the most recent completed frame report.
                const sl::ReflexReport& rep = rstate.frameReport[sl::kReflexFrameReportCount - 1];
                auto diff = [](uint64_t end_t, uint64_t start_t) -> uint64_t {
                    return (end_t >= start_t) ? (end_t - start_t) : 0ull;
                };
                g.reflex_sim_us              = diff(rep.simEndTime, rep.simStartTime);
                g.reflex_render_submit_us    = diff(rep.renderSubmitEndTime, rep.renderSubmitStartTime);
                g.reflex_present_us          = diff(rep.presentEndTime, rep.presentStartTime);
                g.reflex_driver_us           = diff(rep.driverEndTime, rep.driverStartTime);
                g.reflex_os_queue_us         = diff(rep.osRenderQueueEndTime, rep.osRenderQueueStartTime);
                g.reflex_gpu_active_us       = rep.gpuActiveRenderTimeUs;
                g.reflex_gpu_frame_us        = rep.gpuFrameTimeUs;
                g.reflex_total_pc_latency_us = diff(rep.gpuRenderEndTime, rep.simStartTime);
            }
            ReleaseSRWLockExclusive(&g.stats_lock);
        }
    }
}

bool dlss_options_equal(const sl::DLSSOptions& a, const sl::DLSSOptions& b) {
    return a.mode == b.mode &&
           a.outputWidth == b.outputWidth &&
           a.outputHeight == b.outputHeight &&
           a.colorBuffersHDR == b.colorBuffersHDR &&
           a.useAutoExposure == b.useAutoExposure &&
           a.preExposure == b.preExposure &&
           a.exposureScale == b.exposureScale &&
           a.alphaUpscalingEnabled == b.alphaUpscalingEnabled;
}

float halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

}  // namespace

// -------------------------------------------------------------------------------------------------
// Public API implementation
// -------------------------------------------------------------------------------------------------

bool xlup_init(const xlup_init_info& info) {
    if (g.initialized) {
        emit_log(1, "xlup_init called while already initialized");
        return true;
    }

    // Reset state cleanly (cannot memset over SRWLOCK / std::atomic cleanly, so reset fields explicitly).
    g.log_cb                  = info.log_callback;
    g.verbose_log             = info.verbose_log;
    g.signature_verified      = false;
    g.native_device           = info.device;
    g.native_queue            = info.direct_queue;
    g.native_swapchain        = nullptr;
    g.proxy_device            = nullptr;
    g.proxy_queue             = nullptr;
    g.proxy_swapchain         = nullptr;
    g.proxy_swapchain3        = nullptr;
    g.fg_swapchain_hooked     = false;
    g.sc_width                = 0;
    g.sc_height               = 0;
    g.sc_buffer_count         = 0;
    g.sc_format               = DXGI_FORMAT_UNKNOWN;
    g.sc_resizing             = false;
    g.st_dlss                 = {};
    g.st_dlssg                = {};
    g.st_reflex               = {};
    g.st_pcl                  = {};
    g.current_token           = nullptr;
    g.current_host_frame      = UINT64_MAX;
    g.current_sl_frame_id     = 0;
    g.constants_set_frame     = UINT64_MAX;
    g.present_start_marked    = false;
    g.dlss_opts_valid         = false;
    g.reflex_opts_valid       = false;
    g.fg_desired              = false;
    g.fg_wanted_before_resize = false;
    g.fg_active               = false;
    g.fg_tags_active          = false;
    g.dlss_estimated_vram_bytes  = 0;
    g.dlss_eval_count            = 0;
    g.fg_status                  = 0;
    g.fg_min_width_or_height     = 0;
    g.fg_max_generated_frames    = 0;
    g.fg_vsync_supported         = false;
    g.fg_dynamic_mfg_supported   = false;
    g.real_frames_presented      = 0;
    g.generated_frames_presented = 0;
    g.total_frames_presented     = 0;
    g.fg_last_api_error_hr.store(S_OK, std::memory_order_relaxed);
    g.reflex_low_latency_available   = false;
    g.reflex_latency_report_valid    = false;
    g.reflex_flash_driver_controlled = false;
    g.pcl_stats_window_message       = 0;
    g.total_errors.store(0, std::memory_order_relaxed);
    memset(g.dedup, 0, sizeof(g.dedup));
    g.last_error[0]        = '\0';
    g.last_sl_log_error[0] = '\0';

    if (!info.device) {
        record_last_error("xlup_init: device is null");
        emit_log(2, "xlup_init: device is null");
        return false;
    }

    // 1. Resolve absolute path to Streamline plugin folder and sl.interposer.dll.
    // ProgrammingGuide.md §2.1.1: always pass the FULL path to verifyEmbeddedSignature().
    wchar_t plugin_dir[MAX_PATH] = {};
    if (!resolve_streamline_dir(info.streamline_dir, plugin_dir)) {
        record_last_error("xlup_init: failed to resolve Streamline directory path");
        emit_log(2, "xlup_init: failed to resolve Streamline directory path");
        return false;
    }

    wchar_t interposer_path[MAX_PATH] = {};
    _snwprintf_s(interposer_path, _countof(interposer_path), _TRUNCATE, L"%s\\sl.interposer.dll", plugin_dir);

    if (GetFileAttributesW(interposer_path) == INVALID_FILE_ATTRIBUTES) {
        char msg[256];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE, "sl.interposer.dll not found at '%ls'", interposer_path);
        record_last_error(msg);
        emit_log(2, "%s", msg);
        return false;
    }

    // 2. Verify WinVerifyTrust + NVIDIA custom secondary signature (ProgrammingGuide.md §2.1.1).
    if (info.verify_signature) {
        if (!sl::security::verifyEmbeddedSignature(interposer_path)) {
            char msg[256];
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                        "Digital signature verification failed for '%ls'; refusing to load Streamline",
                        interposer_path);
            record_last_error(msg);
            emit_log(2, "%s", msg);
            return false;
        }
        g.signature_verified = true;
        emit_log(0, "Verified NVIDIA embedded signature on '%ls'", interposer_path);
    }

    // 3. Dynamically load sl.interposer.dll (ProgrammingGuideManualHooking.md §4.1).
    g.interposer_dll = LoadLibraryW(interposer_path);
    if (!g.interposer_dll) {
        char msg[256];
        _snprintf_s(msg, sizeof(msg), _TRUNCATE, "LoadLibraryW('%ls') failed (GetLastError=%lu)",
                    interposer_path, GetLastError());
        record_last_error(msg);
        emit_log(2, "%s", msg);
        return false;
    }

    if (!load_core_sl_exports(g.interposer_dll, g.sl)) {
        record_last_error("xlup_init: failed to resolve core exports from sl.interposer.dll");
        FreeLibrary(g.interposer_dll);
        g.interposer_dll = nullptr;
        return false;
    }

    // 4. Build sl::Preferences and call slInit() with Manual Hooking + Frame-Based Resource Tagging
    // (ProgrammingGuideManualHooking.md §3.0; ProgrammingGuide.md §2.2.2 & §2.9).
    const bool req_dlss   = (info.features & XLUP_FEATURE_DLSS_SR) != 0;
    const bool req_dlssg  = (info.features & XLUP_FEATURE_DLSS_FG) != 0;
    // Per ProgrammingGuideDLSS_G.md §8.0: Reflex is mandatory when DLSS-G is requested.
    const bool req_reflex = ((info.features & XLUP_FEATURE_REFLEX) != 0) || req_dlssg;
    // Per ProgrammingGuidePCL.md §1.0: PCL is loaded by default by Streamline; track if requested or Reflex is on.
    const bool req_pcl    = ((info.features & XLUP_FEATURE_PCL) != 0) || req_reflex;

    g.st_dlss.requested   = req_dlss;
    g.st_dlssg.requested  = req_dlssg;
    g.st_reflex.requested = req_reflex;
    g.st_pcl.requested    = req_pcl;

    // Per ProgrammingGuidePCL.md §1.0: PCL is loaded automatically by Streamline (like sl.common)
    // and does not need to be listed in featuresToLoad (adding it would duplicate the entry).
    sl::Feature feat_list[3] = {};
    uint32_t feat_count = 0;
    if (req_dlss)   feat_list[feat_count++] = sl::kFeatureDLSS;
    if (req_dlssg)  feat_list[feat_count++] = sl::kFeatureDLSS_G;
    if (req_reflex) feat_list[feat_count++] = sl::kFeatureReflex;

    wchar_t log_dir_abs[MAX_PATH] = {};
    const wchar_t* log_dir_ptr = nullptr;
    if (info.log_data_dir && info.log_data_dir[0] != L'\0') {
        DWORD n = GetFullPathNameW(info.log_data_dir, MAX_PATH, log_dir_abs, nullptr);
        if (n > 0 && n < MAX_PATH) {
            CreateDirectoryW(log_dir_abs, nullptr);
            log_dir_ptr = log_dir_abs;
        }
    }

    const wchar_t* plugin_paths[1] = {plugin_dir};

    sl::Preferences pref{};
    pref.showConsole        = false;
    pref.logLevel           = info.verbose_log ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    pref.pathsToPlugins     = plugin_paths;
    pref.numPathsToPlugins  = 1;
    pref.pathToLogsAndData  = log_dir_ptr;
    pref.logMessageCallback = &sl_log_callback;
    // Documented manual-hooking flags:
    //   eDisableCLStateTracking      (default; host restores CL state after slEvaluateFeature)
    //   eUseManualHooking            (ProgrammingGuideManualHooking.md §3.0)
    //   eUseFrameBasedResourceTagging (required for slSetTagForFrame, ProgrammingGuide.md §2.9)
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                 sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    if (info.enable_ota) {
        pref.flags |= sl::PreferenceFlags::eAllowOTA | sl::PreferenceFlags::eLoadDownloadedPlugins;
    }
    pref.featuresToLoad    = (feat_count > 0) ? feat_list : nullptr;
    pref.numFeaturesToLoad = feat_count;
    pref.applicationId     = info.application_id;
    if (info.application_id == 0) pref.projectId = info.project_id;  // see xlup_init_info::project_id
    pref.engine            = sl::EngineType::eCustom;
    pref.engineVersion     = "1.0.0";
    pref.renderAPI         = sl::RenderAPI::eD3D12;

    if (!check_sl(g.sl.Init(pref, sl::kSDKVersion), kSiteInit, "slInit")) {
        FreeLibrary(g.interposer_dll);
        g.interposer_dll = nullptr;
        return false;
    }

    // 5. Query per-feature support on the selected adapter BEFORE device binding (ProgrammingGuide.md §2.4).
    LUID luid_copy = info.adapter_luid;
    sl::AdapterInfo adapter_info{};
    adapter_info.deviceLUID            = reinterpret_cast<uint8_t*>(&luid_copy);
    adapter_info.deviceLUIDSizeInBytes = sizeof(LUID);

    probe_feature_support(sl::kFeatureDLSS, adapter_info, g.st_dlss, false);
    probe_feature_support(sl::kFeatureDLSS_G, adapter_info, g.st_dlssg, false);
    probe_feature_support(sl::kFeatureReflex, adapter_info, g.st_reflex, false);
    probe_feature_support(sl::kFeaturePCL, adapter_info, g.st_pcl, false);

    // 6. Inform Streamline of the host's native D3D12 device (ProgrammingGuideManualHooking.md §5.1).
    if (!check_sl(g.sl.SetD3DDevice(info.device), kSiteSetD3DDevice, "slSetD3DDevice")) {
        g.sl.Shutdown();
        FreeLibrary(g.interposer_dll);
        g.interposer_dll = nullptr;
        return false;
    }

    // 7. Re-check feature support AFTER device initialization (ProgrammingGuide.md §2.2.1:
    // a feature may fail slOnPluginStartup on the concrete device and get unloaded).
    probe_feature_support(sl::kFeatureDLSS, adapter_info, g.st_dlss, true);
    probe_feature_support(sl::kFeatureDLSS_G, adapter_info, g.st_dlssg, true);
    probe_feature_support(sl::kFeatureReflex, adapter_info, g.st_reflex, true);
    probe_feature_support(sl::kFeaturePCL, adapter_info, g.st_pcl, true);

    // 8. Obtain an internal SL proxy for ID3D12Device so xlup_create_command_queue() can hook
    // eID3D12Device_CreateCommandQueue (ProgrammingGuideManualHooking.md §4.1).
    {
        void* dev_iface = info.device;
        if (check_sl(g.sl.UpgradeInterface(&dev_iface), kSiteUpgradeDevice, "slUpgradeInterface(ID3D12Device)")) {
            g.proxy_device = static_cast<ID3D12Device*>(dev_iface);
        }
    }

    // 9. Resolve per-feature function pointers via slGetFeatureFunction (requires slSetD3DDevice first).
    if (g.st_dlss.available) {
        bool ok = load_feature_fn(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", g.fn.dlssGetOptimalSettings) &&
                  load_feature_fn(sl::kFeatureDLSS, "slDLSSGetState", g.fn.dlssGetState) &&
                  load_feature_fn(sl::kFeatureDLSS, "slDLSSSetOptions", g.fn.dlssSetOptions);
        if (!ok) {
            g.st_dlss.available = false;
            copy_str(g.st_dlss.reason, sizeof(g.st_dlss.reason), "Failed to resolve DLSS feature functions");
        }
    }
    if (g.st_dlssg.available) {
        bool ok = load_feature_fn(sl::kFeatureDLSS_G, "slDLSSGGetState", g.fn.dlssgGetState) &&
                  load_feature_fn(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g.fn.dlssgSetOptions);
        if (!ok) {
            g.st_dlssg.available = false;
            copy_str(g.st_dlssg.reason, sizeof(g.st_dlssg.reason), "Failed to resolve DLSS-G feature functions");
        }
    }
    if (g.st_reflex.available) {
        bool ok = load_feature_fn(sl::kFeatureReflex, "slReflexGetState", g.fn.reflexGetState) &&
                  load_feature_fn(sl::kFeatureReflex, "slReflexSleep", g.fn.reflexSleep) &&
                  load_feature_fn(sl::kFeatureReflex, "slReflexSetOptions", g.fn.reflexSetOptions);
        if (!ok) {
            g.st_reflex.available = false;
            copy_str(g.st_reflex.reason, sizeof(g.st_reflex.reason), "Failed to resolve Reflex feature functions");
        }
    }
    if (g.st_pcl.available) {
        bool ok = load_feature_fn(sl::kFeaturePCL, "slPCLGetState", g.fn.pclGetState) &&
                  load_feature_fn(sl::kFeaturePCL, "slPCLSetMarker", g.fn.pclSetMarker) &&
                  load_feature_fn(sl::kFeaturePCL, "slPCLSetOptions", g.fn.pclSetOptions);
        if (!ok) {
            g.st_pcl.available = false;
            copy_str(g.st_pcl.reason, sizeof(g.st_pcl.reason), "Failed to resolve PCL feature functions");
        }
    }

    // 10. Initialize Reflex & PCL options/state once.
    // Per ProgrammingGuideReflex.md §4.0: "slReflexSetOptions needs to be called at least once,
    // even when Reflex Low Latency is Off and there is no Reflex UI."
    g.initialized = true;
    if (g.st_reflex.available) {
        xlup_set_reflex_mode(info.initial_reflex, info.reflex_limit_us);
        sl::ReflexState rstate{};
        if (check_sl(g.fn.reflexGetState(rstate), kSiteReflexGetState, "slReflexGetState")) {
            g.reflex_low_latency_available   = rstate.lowLatencyAvailable;
            g.reflex_latency_report_valid    = rstate.latencyReportAvailable;
            g.reflex_flash_driver_controlled = rstate.flashIndicatorDriverControlled;
            g.pcl_stats_window_message       = rstate.statsWindowMessage;
        }
    }
    if (g.st_pcl.available && g.fn.pclGetState) {
        sl::PCLState pstate{};
        if (check_sl(g.fn.pclGetState(pstate), kSitePCLGetState, "slPCLGetState")) {
            if (pstate.statsWindowMessage != 0) {
                g.pcl_stats_window_message = pstate.statsWindowMessage;
            }
            g.st_pcl.enabled = true;
        }
    }
    if (g.st_dlssg.available && g.fn.dlssgGetState) {
        sl::DLSSGState fg_state{};
        if (g.fn.dlssgGetState(g.viewport, fg_state, nullptr) == sl::Result::eOk) {
            g.fg_status                = static_cast<uint32_t>(fg_state.status);
            g.fg_min_width_or_height   = fg_state.minWidthOrHeight;
            g.fg_max_generated_frames  = fg_state.numFramesToGenerateMax;
            g.fg_vsync_supported       = (fg_state.bIsVsyncSupportAvailable == sl::Boolean::eTrue);
            g.fg_dynamic_mfg_supported = (fg_state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
        }
    }

    const bool any_available =
        g.st_dlss.available || g.st_dlssg.available || g.st_reflex.available || g.st_pcl.available;

    emit_log(0, "xlup_init complete: DLSS-SR=%s(%s) DLSS-FG=%s(%s) Reflex=%s(%s) PCL=%s(%s)",
             g.st_dlss.available ? "avail" : "no", g.st_dlss.reason,
             g.st_dlssg.available ? "avail" : "no", g.st_dlssg.reason,
             g.st_reflex.available ? "avail" : "no", g.st_reflex.reason,
             g.st_pcl.available ? "avail" : "no", g.st_pcl.reason);

    if (!any_available) {
        record_last_error("xlup_init: no requested Streamline features are available on this adapter");
        xlup_shutdown();
        return false;
    }
    return true;
}

void xlup_shutdown() {
    if (!g.initialized && !g.interposer_dll) {
        return;
    }

    if (g.initialized) {
        // Clear any held resource tags before freeing features or shutting down (ProgrammingGuide.md §2.9).
        xlup_clear_frame_generation_tags();

        if (g.st_dlssg.available) {
            apply_dlssg_options(false);
            if (g.sl.FreeResources) {
                check_sl(g.sl.FreeResources(sl::kFeatureDLSS_G, g.viewport), kSiteFreeDLSSG,
                         "slFreeResources(DLSS_G)");
            }
        }
        if (g.st_dlss.available && g.sl.FreeResources) {
            check_sl(g.sl.FreeResources(sl::kFeatureDLSS, g.viewport), kSiteFreeDLSS,
                     "slFreeResources(DLSS)");
        }
    }

    release_proxy_swapchain();

    if (g.proxy_queue) {
        g.proxy_queue->Release();
        g.proxy_queue = nullptr;
    }
    if (g.proxy_device) {
        g.proxy_device->Release();
        g.proxy_device = nullptr;
    }

    if (g.initialized && g.sl.Shutdown) {
        // Per ProgrammingGuideManualHooking.md §3.0: slShutdown() runs before destroying D3D12 device/DXGI.
        check_sl(g.sl.Shutdown(), kSiteShutdown, "slShutdown");
    }

    g.initialized = false;
    g.fn = {};
    g.sl = {};
    g.native_device = nullptr;
    g.native_queue  = nullptr;

    if (g.interposer_dll) {
        FreeLibrary(g.interposer_dll);
        g.interposer_dll = nullptr;
    }
}

void xlup_get_stats(xlup_stats* out) {
    if (!out) return;
    *out = {};
    out->initialized        = g.initialized;
    out->signature_verified = g.signature_verified;
    out->dlss_sr            = g.st_dlss;
    out->dlss_fg            = g.st_dlssg;
    out->reflex             = g.st_reflex;
    out->pcl                = g.st_pcl;

    AcquireSRWLockShared(&g.stats_lock);
    out->dlss_estimated_vram_bytes     = g.dlss_estimated_vram_bytes;
    out->dlss_eval_count               = g.dlss_eval_count;
    out->fg_status                     = g.fg_status;
    out->fg_min_width_or_height        = g.fg_min_width_or_height;
    out->fg_max_generated_frames       = g.fg_max_generated_frames;
    out->fg_vsync_supported            = g.fg_vsync_supported;
    out->fg_dynamic_mfg_supported      = g.fg_dynamic_mfg_supported;
    out->fg_swapchain_hooked           = g.fg_swapchain_hooked;
    out->real_frames_presented         = g.real_frames_presented;
    out->generated_frames_presented    = g.generated_frames_presented;
    out->total_frames_presented        = g.total_frames_presented;
    out->fg_last_api_error_hr          = static_cast<HRESULT>(g.fg_last_api_error_hr.load(std::memory_order_relaxed));
    out->reflex_low_latency_available  = g.reflex_low_latency_available;
    out->reflex_latency_report_valid   = g.reflex_latency_report_valid;
    out->reflex_flash_driver_controlled = g.reflex_flash_driver_controlled;
    out->pcl_stats_window_message      = g.pcl_stats_window_message;
    out->reflex_sim_us                 = g.reflex_sim_us;
    out->reflex_render_submit_us       = g.reflex_render_submit_us;
    out->reflex_present_us             = g.reflex_present_us;
    out->reflex_driver_us              = g.reflex_driver_us;
    out->reflex_os_queue_us            = g.reflex_os_queue_us;
    out->reflex_gpu_active_us          = g.reflex_gpu_active_us;
    out->reflex_gpu_frame_us           = g.reflex_gpu_frame_us;
    out->reflex_total_pc_latency_us    = g.reflex_total_pc_latency_us;
    ReleaseSRWLockShared(&g.stats_lock);

    out->total_errors = g.total_errors.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&g.err_lock);
    copy_str(out->last_error, sizeof(out->last_error), g.last_error);
    copy_str(out->last_sl_log_error, sizeof(out->last_sl_log_error), g.last_sl_log_error);
    ReleaseSRWLockShared(&g.err_lock);
}

// -------------------------------------------------------------------------------------------------
// Manual Hooking: Command Queue & Swap Chain
// -------------------------------------------------------------------------------------------------

HRESULT xlup_create_command_queue(const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out_native_queue) {
    if (!desc || !out_native_queue) return E_INVALIDARG;
    *out_native_queue = nullptr;

    if (!g.initialized || !g.proxy_device) {
        return g.native_device ? g.native_device->CreateCommandQueue(desc, riid, out_native_queue) : E_FAIL;
    }

    // Per ProgrammingGuideManualHooking.md §4.1 (eID3D12Device_CreateCommandQueue):
    // call through the SL device proxy, then unwrap the native queue via slGetNativeInterface.
    ID3D12CommandQueue* proxy_q = nullptr;
    HRESULT hr = g.proxy_device->CreateCommandQueue(desc, IID_PPV_ARGS(&proxy_q));
    if (FAILED(hr)) return hr;

    void* native_q_void = nullptr;
    if (!check_sl(g.sl.GetNativeInterface(proxy_q, &native_q_void), kSiteGetNativeQueue,
                  "slGetNativeInterface(ID3D12CommandQueue)")) {
        proxy_q->Release();
        return E_FAIL;
    }

    ID3D12CommandQueue* native_q = static_cast<ID3D12CommandQueue*>(native_q_void);
    if (desc->Type == D3D12_COMMAND_LIST_TYPE_DIRECT && !g.proxy_queue) {
        g.proxy_queue  = proxy_q;  // Retain proxy for CreateSwapChainForHwnd.
        g.native_queue = native_q;
    } else {
        proxy_q->Release();
    }

    hr = native_q->QueryInterface(riid, out_native_queue);
    native_q->Release();
    return hr;
}

HRESULT xlup_create_swapchain_for_hwnd(
    IDXGIFactory2*                         factory,
    ID3D12CommandQueue*                    direct_queue,
    HWND                                   hwnd,
    const DXGI_SWAP_CHAIN_DESC1*           desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc,
    IDXGIOutput*                           restrict_output,
    IDXGISwapChain1**                      out_native_swapchain) {
    if (!factory || !direct_queue || !desc || !out_native_swapchain) return E_INVALIDARG;
    *out_native_swapchain = nullptr;

    if (!g.initialized) {
        return factory->CreateSwapChainForHwnd(direct_queue, hwnd, desc, fullscreen_desc, restrict_output,
                                               out_native_swapchain);
    }

    // Per ProgrammingGuideManualHooking.md §4.1 (eIDXGIFactory_CreateSwapChainForHwnd):
    // upgrade native factory to an SL proxy factory so DLSS-G's CreateSwapChainForHwnd hook runs.
    void* factory_iface = factory;
    if (!check_sl(g.sl.UpgradeInterface(&factory_iface), kSiteUpgradeFactory, "slUpgradeInterface(IDXGIFactory)")) {
        return factory->CreateSwapChainForHwnd(direct_queue, hwnd, desc, fullscreen_desc, restrict_output,
                                               out_native_swapchain);
    }
    IDXGIFactory2* proxy_factory = static_cast<IDXGIFactory2*>(factory_iface);

    // Prefer our SL proxy command queue if it matches the caller's direct_queue; otherwise pass native queue
    // (DXGIFactory::CreateSwapChainForHwnd handles native ID3D12CommandQueue as well).
    IUnknown* queue_for_sc = (g.proxy_queue && direct_queue == g.native_queue)
                                 ? static_cast<IUnknown*>(g.proxy_queue)
                                 : static_cast<IUnknown*>(direct_queue);

    IDXGISwapChain1* proxy_sc1 = nullptr;
    HRESULT hr = proxy_factory->CreateSwapChainForHwnd(queue_for_sc, hwnd, desc, fullscreen_desc,
                                                       restrict_output, &proxy_sc1);
    proxy_factory->Release();
    if (FAILED(hr) || !proxy_sc1) {
        return hr;
    }

    // Store the SL proxy swap chain internally and hand the caller the native swap chain
    // (ProgrammingGuideManualHooking.md §4.1: "use native interfaces EVERYWHERE EXCEPT for hooked APIs").
    release_proxy_swapchain();
    g.proxy_swapchain = proxy_sc1;
    g.proxy_swapchain->QueryInterface(IID_PPV_ARGS(&g.proxy_swapchain3));
    g.fg_swapchain_hooked = true;

    void* native_sc_void = nullptr;
    if (!check_sl(g.sl.GetNativeInterface(proxy_sc1, &native_sc_void), kSiteGetNativeSwapChain,
                  "slGetNativeInterface(IDXGISwapChain)")) {
        // Fallback: return proxy directly if unwrap failed (AddRef so caller owns a ref).
        proxy_sc1->AddRef();
        *out_native_swapchain = proxy_sc1;
        g.native_swapchain    = proxy_sc1;
        cache_swapchain_desc(proxy_sc1);
        return S_OK;
    }

    IDXGISwapChain1* native_sc1 = nullptr;
    IUnknown* native_unk = static_cast<IUnknown*>(native_sc_void);
    hr = native_unk->QueryInterface(IID_PPV_ARGS(&native_sc1));
    native_unk->Release();
    if (FAILED(hr)) {
        release_proxy_swapchain();
        return hr;
    }

    g.native_swapchain = native_sc1;
    cache_swapchain_desc(g.proxy_swapchain);
    *out_native_swapchain = native_sc1;
    return S_OK;
}

void xlup_swapchain_created(IDXGISwapChain* swapchain) {
    if (!g.initialized || !swapchain) return;

    // If already created via xlup_create_swapchain_for_hwnd(), just refresh cached desc.
    if (g.proxy_swapchain && (swapchain == g.native_swapchain || swapchain == g.proxy_swapchain)) {
        cache_swapchain_desc(g.proxy_swapchain);
        return;
    }

    // Fallback when host created swapchain without xlup_create_swapchain_for_hwnd():
    // upgrade the swapchain via slUpgradeInterface so presentCommon() and ResizeBuffers hooks run
    // (ProgrammingGuideManualHooking.md §2.0 Warning: "failing to invoke presentCommon() leads to
    // incorrect behavior and memory growth").
    release_proxy_swapchain();
    void* sc_iface = swapchain;
    if (check_sl(g.sl.UpgradeInterface(&sc_iface), kSiteUpgradeSwapChain, "slUpgradeInterface(IDXGISwapChain)")) {
        g.proxy_swapchain = static_cast<IDXGISwapChain*>(sc_iface);
        g.proxy_swapchain->QueryInterface(IID_PPV_ARGS(&g.proxy_swapchain3));
        g.native_swapchain    = swapchain;
        g.fg_swapchain_hooked = false;  // Factory CreateSwapChainForHwnd was bypassed; DLSS-G did not attach.
        cache_swapchain_desc(g.proxy_swapchain);
        if (g.st_dlssg.available) {
            emit_log(1, "xlup_swapchain_created: swapchain bypassed xlup_create_swapchain_for_hwnd(); "
                        "presentCommon() is hooked, but DLSS-G requires factory interception at creation");
        }
    }
}

void xlup_swapchain_resizing() {
    if (!g.initialized) return;
    g.sc_resizing = true;

    // Per ProgrammingGuideDLSS_G.md §12.0 & §17.0:
    // turn DLSS-G off before ResizeBuffers / fullscreen changes to avoid DXGI deadlocks.
    g.fg_wanted_before_resize = g.fg_desired;
    if (g.fg_active) {
        apply_dlssg_options(false);
    }

    // Release all global Streamline resource references so ResizeBuffers succeeds.
    xlup_clear_frame_generation_tags();
}

void xlup_swapchain_resized(uint32_t width, uint32_t height, uint32_t buffer_count, DXGI_FORMAT format) {
    if (!g.initialized) return;
    g.sc_resizing = false;
    if (width > 0) g.sc_width = width;
    if (height > 0) g.sc_height = height;
    if (buffer_count > 0) g.sc_buffer_count = buffer_count;
    if (format != DXGI_FORMAT_UNKNOWN) g.sc_format = format;

    // Force DLSS options refresh on next upscale if resolution changed.
    g.dlss_opts_valid = false;

    if (g.fg_wanted_before_resize && g.st_dlssg.available) {
        apply_dlssg_options(true);
    }
}

void xlup_swapchain_destroying() {
    if (!g.initialized) return;
    g.fg_desired = false;
    if (g.fg_active) {
        apply_dlssg_options(false);
    }
    xlup_clear_frame_generation_tags();
    release_proxy_swapchain();
}

HRESULT xlup_swapchain_get_buffer(IDXGISwapChain* swapchain, UINT buffer, REFIID riid, void** pp_surface) {
    // Hook: eIDXGISwapChain_GetBuffer (sl_hooks.h).
    IDXGISwapChain* target = (g.initialized && g.proxy_swapchain) ? g.proxy_swapchain : swapchain;
    return target ? target->GetBuffer(buffer, riid, pp_surface) : E_INVALIDARG;
}

UINT xlup_swapchain_get_current_back_buffer_index(IDXGISwapChain* swapchain) {
    // Hook: eIDXGISwapChain_GetCurrentBackBufferIndex (sl_hooks.h; required by DLSS-G, sl_dlss_g.h:138).
    if (g.initialized && g.proxy_swapchain3) {
        return g.proxy_swapchain3->GetCurrentBackBufferIndex();
    }
    if (swapchain) {
        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&sc3)))) {
            UINT idx = sc3->GetCurrentBackBufferIndex();
            sc3->Release();
            return idx;
        }
    }
    return 0;
}

HRESULT xlup_swapchain_get_desc(IDXGISwapChain* swapchain, DXGI_SWAP_CHAIN_DESC* desc) {
    // Hook: eIDXGISwapChain_GetDesc (sl_hooks.h).
    IDXGISwapChain* target = (g.initialized && g.proxy_swapchain) ? g.proxy_swapchain : swapchain;
    return target ? target->GetDesc(desc) : E_INVALIDARG;
}

HRESULT xlup_swapchain_resize_buffers(IDXGISwapChain* swapchain, UINT buffer_count, UINT width, UINT height,
                                      DXGI_FORMAT new_format, UINT swapchain_flags) {
    // Hook: eIDXGISwapChain_ResizeBuffers (sl_hooks.h).
    xlup_swapchain_resizing();
    IDXGISwapChain* target = (g.initialized && g.proxy_swapchain) ? g.proxy_swapchain : swapchain;
    if (!target) return E_INVALIDARG;

    HRESULT hr = target->ResizeBuffers(buffer_count, width, height, new_format, swapchain_flags);
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(target->GetDesc(&d))) {
            xlup_swapchain_resized(d.BufferDesc.Width, d.BufferDesc.Height, d.BufferCount, d.BufferDesc.Format);
        } else {
            xlup_swapchain_resized(width, height, buffer_count, new_format);
        }
    }
    return hr;
}

HRESULT xlup_swapchain_resize_buffers1(IDXGISwapChain3* swapchain, UINT buffer_count, UINT width, UINT height,
                                       DXGI_FORMAT format, UINT swapchain_flags,
                                       const UINT* creation_node_mask, IUnknown* const* present_queues) {
    // Hook: eIDXGISwapChain_ResizeBuffers1 (sl_hooks.h).
    xlup_swapchain_resizing();
    IDXGISwapChain3* target = (g.initialized && g.proxy_swapchain3) ? g.proxy_swapchain3 : swapchain;
    if (!target) return E_INVALIDARG;

    HRESULT hr = target->ResizeBuffers1(buffer_count, width, height, format, swapchain_flags,
                                        creation_node_mask, present_queues);
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(target->GetDesc(&d))) {
            xlup_swapchain_resized(d.BufferDesc.Width, d.BufferDesc.Height, d.BufferCount, d.BufferDesc.Format);
        } else {
            xlup_swapchain_resized(width, height, buffer_count, format);
        }
    }
    return hr;
}

HRESULT xlup_swapchain_set_fullscreen_state(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* target_out) {
    // Hook: eIDXGISwapChain_SetFullscreenState (sl_hooks.h).
    // Per ProgrammingGuideDLSS_G.md §12.0: suspend DLSS-G during fullscreen transitions.
    const bool was_fg = g.fg_active;
    if (was_fg) apply_dlssg_options(false);

    IDXGISwapChain* target = (g.initialized && g.proxy_swapchain) ? g.proxy_swapchain : swapchain;
    HRESULT hr = target ? target->SetFullscreenState(fullscreen, target_out) : E_INVALIDARG;

    if (was_fg && SUCCEEDED(hr)) apply_dlssg_options(true);
    return hr;
}

HRESULT xlup_present(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags) {
    // Hook: eIDXGISwapChain_Present (sl_hooks.h; executes DLSS-G + sl.common's presentCommon()).
    IDXGISwapChain* target = (g.initialized && g.proxy_swapchain) ? g.proxy_swapchain : swapchain;
    if (!target) return E_INVALIDARG;

    // If the caller did not emit present_start explicitly, bracket Present() automatically so DLSS-G
    // always receives synchronized present markers (ProgrammingGuideDLSS_G.md §8.0).
    const bool auto_marker = g.initialized && !g.present_start_marked;
    if (auto_marker) {
        xlup_set_marker(xlup_marker::present_start);
    }

    HRESULT hr = target->Present(sync_interval, flags);

    if (auto_marker) {
        xlup_set_marker(xlup_marker::present_end);
    }
    g.present_start_marked = false;

    if (g.initialized && SUCCEEDED(hr)) {
        poll_post_present_state();
    }
    return hr;
}

HRESULT xlup_present1(IDXGISwapChain1* swapchain, UINT sync_interval, UINT flags,
                      const DXGI_PRESENT_PARAMETERS* present_params) {
    // Hook: eIDXGISwapChain_Present1 (sl_hooks.h).
    IDXGISwapChain1* target = nullptr;
    if (g.initialized && g.proxy_swapchain3) {
        target = g.proxy_swapchain3;
    } else {
        target = swapchain;
    }
    if (!target) return E_INVALIDARG;

    const bool auto_marker = g.initialized && !g.present_start_marked;
    if (auto_marker) {
        xlup_set_marker(xlup_marker::present_start);
    }

    HRESULT hr = target->Present1(sync_interval, flags, present_params);

    if (auto_marker) {
        xlup_set_marker(xlup_marker::present_end);
    }
    g.present_start_marked = false;

    if (g.initialized && SUCCEEDED(hr)) {
        poll_post_present_state();
    }
    return hr;
}

// -------------------------------------------------------------------------------------------------
// Per-frame API
// -------------------------------------------------------------------------------------------------

bool xlup_frame_begin(uint64_t frame_index) {
    if (!g.initialized) return false;

    // Map caller frame_index (which may start at 0) to a non-zero 32-bit Streamline frame index
    // (sl.cpp uses 0 as an uninitialized sentinel in diagnostics and Reflex camera tracking).
    uint32_t sl_idx = static_cast<uint32_t>(frame_index) + 1u;
    if (sl_idx == 0) sl_idx = 1u;

    sl::FrameToken* token = nullptr;
    if (!check_sl(g.sl.GetNewFrameToken(token, &sl_idx), kSiteFrameToken, "slGetNewFrameToken")) {
        return false;
    }
    g.current_token        = token;
    g.current_host_frame   = frame_index;
    g.current_sl_frame_id  = sl_idx;
    g.present_start_marked = false;

    // Per ProgrammingGuideReflex.md §4.0 & §8.0: ALWAYS call slReflexSleep when Reflex is supported,
    // even when Reflex Low Latency mode is Off (required for PCL / Reflex QA verification).
    if (g.st_reflex.available && g.fn.reflexSleep) {
        check_sl(g.fn.reflexSleep(*g.current_token), kSiteReflexSleep, "slReflexSleep");
    }
    return true;
}

void xlup_set_marker(xlup_marker marker) {
    if (!g.initialized || !g.current_token) return;
    if (marker == xlup_marker::present_start) {
        g.present_start_marked = true;
    }
    // Per ProgrammingGuidePCL.md §2.0 & ProgrammingGuideReflex.md §4.0:
    // always send PCL markers whenever PCL is supported, regardless of Reflex enablement.
    if (g.st_pcl.available && g.fn.pclSetMarker) {
        check_sl(g.fn.pclSetMarker(to_sl_marker(marker), *g.current_token), kSitePCLSetMarker, "slPCLSetMarker");
    }
}

bool xlup_handle_window_message(UINT msg) {
    if (!g.initialized || !g.st_pcl.available || !g.fn.pclSetMarker) return false;
    const uint32_t ping_msg = g.pcl_stats_window_message;
    if (ping_msg == 0 || msg != ping_msg) return false;

    // Per ProgrammingGuidePCL.md §3.0: tag ping with next frame index if called from message pump
    // before simulation starts, or current frame token if already started.
    sl::FrameToken* token = g.current_token;
    if (!token) {
        uint32_t next_idx = g.current_sl_frame_id + 1u;
        if (next_idx == 0) next_idx = 1u;
        if (g.sl.GetNewFrameToken(token, &next_idx) != sl::Result::eOk || !token) {
            return false;
        }
    }
    check_sl(g.fn.pclSetMarker(sl::PCLMarker::ePCLatencyPing, *token), kSitePCLSetMarker, "slPCLSetMarker(Ping)");
    return true;
}

bool xlup_set_reflex_mode(xlup_reflex_mode mode, uint32_t frame_limit_us) {
    if (!g.initialized || !g.st_reflex.available || !g.fn.reflexSetOptions) return false;

    const sl::ReflexMode sl_mode = to_sl_reflex_mode(mode);
    // Per ProgrammingGuideReflex.md §4.0: skip redundant calls when options have not changed.
    if (g.reflex_opts_valid && g.reflex_mode_cached == sl_mode && g.reflex_limit_cached == frame_limit_us) {
        return true;
    }

    sl::ReflexOptions opts{};
    opts.mode                 = sl_mode;
    opts.frameLimitUs         = frame_limit_us;
    opts.useMarkersToOptimize = false;  // Documented default (sl_reflex.h:51-53).
    opts.virtualKey           = 0;      // Use Windows ping message, not F13 hotkey (ProgrammingGuideReflex.md §8.0).
    opts.idThread             = 0;

    if (!check_sl(g.fn.reflexSetOptions(opts), kSiteReflexSetOptions, "slReflexSetOptions")) {
        return false;
    }
    g.reflex_opts_valid   = true;
    g.reflex_mode_cached  = sl_mode;
    g.reflex_limit_cached = frame_limit_us;
    g.st_reflex.enabled   = (mode != xlup_reflex_mode::off);
    return true;
}

bool xlup_set_constants(const xlup_constants& c) {
    if (!g.initialized) return false;

    // Ensure a valid frame token exists for this frame.
    if (!g.current_token || (c.frame_index != 0 && c.frame_index != g.current_host_frame)) {
        uint32_t sl_idx = static_cast<uint32_t>(c.frame_index) + 1u;
        if (sl_idx == 0) sl_idx = 1u;
        sl::FrameToken* token = nullptr;
        if (!check_sl(g.sl.GetNewFrameToken(token, &sl_idx), kSiteFrameToken, "slGetNewFrameToken")) {
            return false;
        }
        g.current_token       = token;
        g.current_host_frame  = c.frame_index;
        g.current_sl_frame_id = sl_idx;
    }

    // Per ProgrammingGuideDLSS_G.md §17.0: do not set common constants multiple times per frame.
    if (g.constants_set_frame == g.current_host_frame) {
        return true;
    }

    sl::Constants sc{};
    sc.cameraViewToClip = to_sl_mat(c.camera_view_to_clip);
    if (is_zero_mat(c.clip_to_camera_view)) {
        sl::matrixFullInvert(sc.clipToCameraView, sc.cameraViewToClip);
    } else {
        sc.clipToCameraView = to_sl_mat(c.clip_to_camera_view);
    }

    sc.clipToPrevClip = to_sl_mat(c.clip_to_prev_clip);
    if (is_zero_mat(c.prev_clip_to_clip)) {
        sl::matrixFullInvert(sc.prevClipToClip, sc.clipToPrevClip);
    } else {
        sc.prevClipToClip = to_sl_mat(c.prev_clip_to_clip);
    }

    sc.jitterOffset          = sl::float2(c.jitter_offset[0], c.jitter_offset[1]);
    sc.mvecScale             = sl::float2(c.mvec_scale[0], c.mvec_scale[1]);
    sc.cameraPinholeOffset   = sl::float2(0.0f, 0.0f);
    sc.cameraPos             = sl::float3(c.camera_pos[0], c.camera_pos[1], c.camera_pos[2]);
    sc.cameraUp              = sl::float3(c.camera_up[0], c.camera_up[1], c.camera_up[2]);
    sc.cameraRight           = sl::float3(c.camera_right[0], c.camera_right[1], c.camera_right[2]);
    sc.cameraFwd             = sl::float3(c.camera_fwd[0], c.camera_fwd[1], c.camera_fwd[2]);
    sc.cameraNear            = c.camera_near;
    sc.cameraFar             = c.camera_far;
    sc.cameraFOV             = c.camera_fov_rad;
    sc.cameraAspectRatio     = c.camera_aspect;
    sc.motionVectorsInvalidValue = c.camera_motion_included ? sl::INVALID_FLOAT : c.mvec_invalid_value;

    sc.depthInverted           = c.depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.cameraMotionIncluded    = c.camera_motion_included ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectors3D         = c.motion_vectors_3d ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.reset                   = c.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.orthographicProjection  = c.orthographic_projection ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectorsDilated    = c.motion_vectors_dilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    sc.motionVectorsJittered   = c.motion_vectors_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;

    if (!check_sl(g.sl.SetConstants(sc, *g.current_token, g.viewport), kSiteSetConstants, "slSetConstants")) {
        return false;
    }
    g.constants_set_frame = g.current_host_frame;
    return true;
}

bool xlup_upscale(ID3D12GraphicsCommandList* cmd_list, const xlup_upscale_inputs& in) {
    if (!g.initialized || !g.st_dlss.available || !g.current_token || !cmd_list) return false;
    if (in.quality == xlup_quality::off) {
        g.st_dlss.enabled = false;
        return false;
    }
    if (!in.color_in || !in.depth || !in.motion_vectors || !in.color_out ||
        in.output_width == 0 || in.output_height == 0) {
        return false;
    }

    // 1. Update DLSS options only when changed (ProgrammingGuideDLSS.md §5.0).
    // Presets remain sl::DLSSPreset::eDefault (documented default in sl_dlss.h:91-96 so driver/OTA picks optimal).
    sl::DLSSOptions opts{};
    opts.mode                  = to_sl_dlss_mode(in.quality);
    opts.outputWidth           = in.output_width;
    opts.outputHeight          = in.output_height;
    opts.preExposure           = in.pre_exposure;
    opts.exposureScale         = in.exposure_scale;
    opts.colorBuffersHDR       = in.hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    // Per ProgrammingGuideDLSS.md §4.0: if exposure texture is absent, auto-exposure is enabled.
    opts.useAutoExposure       = (in.auto_exposure || in.exposure == nullptr) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    opts.alphaUpscalingEnabled = in.alpha_upscaling ? sl::Boolean::eTrue : sl::Boolean::eFalse;

    if (!g.dlss_opts_valid || !dlss_options_equal(opts, g.dlss_opts_cached)) {
        if (!check_sl(g.fn.dlssSetOptions(g.viewport, opts), kSiteDLSSSetOptions, "slDLSSSetOptions")) {
            return false;
        }
        g.dlss_opts_cached = opts;
        g.dlss_opts_valid  = true;

        // Refresh VRAM estimate whenever options change (ProgrammingGuideDLSS.md §9.0).
        if (g.fn.dlssGetState) {
            sl::DLSSState st{};
            if (g.fn.dlssGetState(g.viewport, st) == sl::Result::eOk) {
                AcquireSRWLockExclusive(&g.stats_lock);
                g.dlss_estimated_vram_bytes = st.estimatedVRAMUsageInBytes;
                ReleaseSRWLockExclusive(&g.stats_lock);
            }
        }
    }

    // 2. Pass resource tags as LOCAL inputs to slEvaluateFeature() (ProgrammingGuide.md §2.9).
    // Local tags carry the exact D3D12 resource states valid on cmd_list right now without clobbering
    // global tags needed by DLSS-G at Present(), and avoid unnecessary internal VRAM copies.
    sl::Resource r_in(sl::ResourceType::eTex2d, in.color_in, static_cast<uint32_t>(in.color_in_state));
    sl::Resource r_out(sl::ResourceType::eTex2d, in.color_out, static_cast<uint32_t>(in.color_out_state));
    sl::Resource r_depth(sl::ResourceType::eTex2d, in.depth, static_cast<uint32_t>(in.depth_state));
    sl::Resource r_mvec(sl::ResourceType::eTex2d, in.motion_vectors, static_cast<uint32_t>(in.mvec_state));
    sl::Resource r_exp(sl::ResourceType::eTex2d, in.exposure, static_cast<uint32_t>(in.exposure_state));

    const sl::Extent e_in    = to_sl_extent(in.color_in_extent);
    const sl::Extent e_out   = to_sl_extent(in.color_out_extent);
    const sl::Extent e_depth = to_sl_extent(in.depth_extent);
    const sl::Extent e_mvec  = to_sl_extent(in.mvec_extent);

    sl::ResourceTag t_in(&r_in, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate,
                         e_in ? &e_in : nullptr);
    sl::ResourceTag t_out(&r_out, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate,
                          e_out ? &e_out : nullptr);
    sl::ResourceTag t_depth(&r_depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate,
                            e_depth ? &e_depth : nullptr);
    sl::ResourceTag t_mvec(&r_mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate,
                           e_mvec ? &e_mvec : nullptr);
    sl::ResourceTag t_exp(&r_exp, sl::kBufferTypeExposure, sl::ResourceLifecycle::eValidUntilEvaluate, nullptr);

    const sl::BaseStructure* inputs[6] = {};
    uint32_t n = 0;
    inputs[n++] = &g.viewport;
    inputs[n++] = &t_in;
    inputs[n++] = &t_out;
    inputs[n++] = &t_depth;
    inputs[n++] = &t_mvec;
    if (in.exposure) {
        inputs[n++] = &t_exp;
    }

    if (!check_sl(g.sl.EvaluateFeature(sl::kFeatureDLSS, *g.current_token, inputs, n, cmd_list),
                  kSiteDLSSEval, "slEvaluateFeature(DLSS)")) {
        return false;
    }

    g.st_dlss.enabled = true;
    AcquireSRWLockExclusive(&g.stats_lock);
    g.dlss_eval_count += 1;
    ReleaseSRWLockExclusive(&g.stats_lock);

    // Note (ProgrammingGuideManualHooking.md §7.0): caller must restore its command list state
    // (descriptor heaps, root signature, PSO) after xlup_upscale() returns.
    return true;
}

bool xlup_tag_for_frame_generation(ID3D12GraphicsCommandList* cmd_list, const xlup_fg_inputs& in) {
    if (!g.initialized || !g.current_token) return false;

    sl::Resource    res[5] = {
        sl::Resource(sl::ResourceType::eTex2d, nullptr, 0),
        sl::Resource(sl::ResourceType::eTex2d, nullptr, 0),
        sl::Resource(sl::ResourceType::eTex2d, nullptr, 0),
        sl::Resource(sl::ResourceType::eTex2d, nullptr, 0),
        sl::Resource(sl::ResourceType::eTex2d, nullptr, 0),
    };
    sl::Extent      ext[5] = {};
    sl::ResourceTag tags[5] = {
        sl::ResourceTag(nullptr, 0, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, 0, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, 0, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, 0, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, 0, sl::ResourceLifecycle::eValidUntilPresent),
    };
    uint32_t count = 0;

    auto add_tag = [&](ID3D12Resource* ptr, D3D12_RESOURCE_STATES st, const xlup_extent& e,
                       xlup_resource_lifecycle lc, sl::BufferType type) {
        res[count]  = sl::Resource(sl::ResourceType::eTex2d, ptr, static_cast<uint32_t>(st));
        ext[count]  = to_sl_extent(e);
        tags[count] = sl::ResourceTag(&res[count], type, to_sl_lifecycle(lc), ext[count] ? &ext[count] : nullptr);
        ++count;
    };

    if (in.hudless_color) {
        add_tag(in.hudless_color, in.hudless_state, in.hudless_extent, in.hudless_lifecycle,
                sl::kBufferTypeHUDLessColor);
    }
    if (in.depth) {
        add_tag(in.depth, in.depth_state, in.depth_extent, in.depth_lifecycle, sl::kBufferTypeDepth);
    }
    if (in.motion_vectors) {
        add_tag(in.motion_vectors, in.mvec_state, in.mvec_extent, in.mvec_lifecycle, sl::kBufferTypeMotionVectors);
    }
    if (in.ui_color_alpha) {
        add_tag(in.ui_color_alpha, in.ui_state, in.ui_extent, in.ui_lifecycle, sl::kBufferTypeUIColorAndAlpha);
    }
    // Per ProgrammingGuideDLSS_G.md §5.2: backbuffer tag is optional; passing nullptr with subrect extent is valid.
    if (in.backbuffer) {
        add_tag(in.backbuffer, in.backbuffer_state, in.backbuffer_extent,
                xlup_resource_lifecycle::valid_until_present, sl::kBufferTypeBackbuffer);
    } else if (in.backbuffer_extent.width > 0 && in.backbuffer_extent.height > 0) {
        ext[count]  = to_sl_extent(in.backbuffer_extent);
        tags[count] = sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer,
                                      sl::ResourceLifecycle::eValidUntilPresent, &ext[count]);
        ++count;
    }

    if (count == 0) return true;

    if (!check_sl(g.sl.SetTagForFrame(*g.current_token, g.viewport, tags, count, cmd_list),
                  kSiteTagFG, "slSetTagForFrame(DLSS-G)")) {
        return false;
    }
    g.fg_tags_active = true;
    return true;
}

void xlup_clear_frame_generation_tags() {
    if (!g.initialized || !g.fg_tags_active || !g.sl.SetTagForFrame) return;

    // Need a valid FrameToken to clear tags with slSetTagForFrame (ProgrammingGuide.md §2.9).
    sl::FrameToken* token = g.current_token;
    if (!token) {
        uint32_t idx = g.current_sl_frame_id ? g.current_sl_frame_id : 1u;
        if (g.sl.GetNewFrameToken(token, &idx) != sl::Result::eOk || !token) {
            g.fg_tags_active = false;
            return;
        }
    }

    sl::ResourceTag nulls[5] = {
        sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent),
    };
    check_sl(g.sl.SetTagForFrame(*token, g.viewport, nulls, _countof(nulls), nullptr),
             kSiteClearTags, "slSetTagForFrame(clear)");
    g.fg_tags_active = false;
}

bool xlup_set_frame_generation(bool on) {
    g.fg_desired = on;
    if (g.sc_resizing) {
        g.fg_wanted_before_resize = on;
        return true;
    }
    return apply_dlssg_options(on);
}

bool xlup_set_frame_generation_loaded(bool loaded) {
    if (!g.initialized || !g.st_dlssg.requested || !g.sl.SetFeatureLoaded) return false;
    // Per ProgrammingGuideDLSS_G.md §18.0: caller must idle GPU and destroy swapchain before calling this.
    if (!check_sl(g.sl.SetFeatureLoaded(sl::kFeatureDLSS_G, loaded), kSiteDLSSGSetLoaded,
                  "slSetFeatureLoaded(DLSS_G)")) {
        return false;
    }
    if (!loaded) {
        g.fg_active        = false;
        g.st_dlssg.enabled = false;
    }
    return true;
}

// -------------------------------------------------------------------------------------------------
// Optimal Render Size & Halton(2, 3) Jitter Helpers
// -------------------------------------------------------------------------------------------------

bool xlup_optimal_render_size(uint32_t output_w, uint32_t output_h, xlup_quality quality, xlup_render_size* out) {
    if (!out || output_w == 0 || output_h == 0) return false;
    *out = {};

    if (quality == xlup_quality::off) {
        out->render_w = out->min_w = out->max_w = output_w;
        out->render_h = out->min_h = out->max_h = output_h;
        out->from_streamline = false;
        return true;
    }

    // Query Streamline's slDLSSGetOptimalSettings when DLSS SR is available (ProgrammingGuideDLSS.md §3.0).
    if (g.initialized && g.st_dlss.available && g.fn.dlssGetOptimalSettings) {
        sl::DLSSOptions opts{};
        opts.mode         = to_sl_dlss_mode(quality);
        opts.outputWidth  = output_w;
        opts.outputHeight = output_h;

        sl::DLSSOptimalSettings settings{};
        if (check_sl(g.fn.dlssGetOptimalSettings(opts, settings), kSiteDLSSOptimal, "slDLSSGetOptimalSettings") &&
            settings.optimalRenderWidth > 0 && settings.optimalRenderHeight > 0) {
            out->render_w        = settings.optimalRenderWidth;
            out->render_h        = settings.optimalRenderHeight;
            out->min_w           = settings.renderWidthMin;
            out->min_h           = settings.renderHeightMin;
            out->max_w           = settings.renderWidthMax;
            out->max_h           = settings.renderHeightMax;
            out->sharpness       = settings.optimalSharpness;
            out->from_streamline = true;
            return true;
        }
    }

    // Fallback to standard NVIDIA DLSS scaling ratios when DLSS SR is unavailable.
    double scale = 1.0;
    switch (quality) {
    case xlup_quality::ultra_performance: scale = 3.0;  break;
    case xlup_quality::performance:       scale = 2.0;  break;
    case xlup_quality::balanced:          scale = 1.72; break;
    case xlup_quality::quality:           scale = 1.5;  break;
    case xlup_quality::ultra_quality:     scale = 1.3;  break;
    case xlup_quality::dlaa:
    default:                              scale = 1.0;  break;
    }
    auto round_even = [](double v) -> uint32_t {
        uint32_t u = static_cast<uint32_t>(std::lround(v));
        if (u < 2u) u = 2u;
        return (u + 1u) & ~1u;
    };
    out->render_w        = round_even(static_cast<double>(output_w) / scale);
    out->render_h        = round_even(static_cast<double>(output_h) / scale);
    out->min_w           = out->render_w;
    out->min_h           = out->render_h;
    out->max_w           = output_w;
    out->max_h           = output_h;
    out->from_streamline = false;
    return true;
}

uint32_t xlup_jitter_phase_count(uint32_t render_width, uint32_t output_width) {
    // NVIDIA DLSS Programming Guide §3.4 (Camera Jitter):
    //   phase_count = ceil(base_phases * (output_width / render_width)^2), base_phases = 8.
    //   1.0x (DLAA) -> 8, 1.5x (Quality) -> 18, 1.7x (Balanced) -> 24, 2.0x (Perf) -> 32, 3.0x (UltraPerf) -> 72.
    if (render_width == 0 || output_width == 0) return 8u;
    const double ratio  = static_cast<double>(output_width) / static_cast<double>(render_width);
    const double phases = std::ceil(8.0 * ratio * ratio);
    return (phases < 8.0) ? 8u : static_cast<uint32_t>(phases);
}

void xlup_jitter_offset(uint64_t frame_index, uint32_t phase_count, float* out_x, float* out_y) {
    if (phase_count == 0) phase_count = 8u;
    // 1-based Halton(2, 3) index so sample 0 is (0.5, 1/3) rather than (0, 0), centered to [-0.5, +0.5].
    const uint32_t idx = static_cast<uint32_t>(frame_index % phase_count) + 1u;
    if (out_x) *out_x = halton(idx, 2u) - 0.5f;
    if (out_y) *out_y = halton(idx, 3u) - 0.5f;
}
