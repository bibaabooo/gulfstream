// xlup: NVIDIA Streamline (DLSS Super Resolution, DLSS Frame Generation, Reflex, PCL) wrapper
// using Streamline's Manual Hooking path. No Streamline headers or types are exposed here.
#pragma once

#include <cstdint>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#if defined(XLUP_STATIC)
#define XLUP_API
#elif defined(XLUP_EXPORTS)
#define XLUP_API __declspec(dllexport)
#else
#define XLUP_API __declspec(dllimport)
#endif

// Bitmask of Streamline features to request at initialization.
enum xlup_feature_flags : uint32_t {
    XLUP_FEATURE_NONE    = 0,
    XLUP_FEATURE_DLSS_SR = 1u << 0,
    XLUP_FEATURE_DLSS_FG = 1u << 1,  // Requires Reflex; xlup automatically requests Reflex when this bit is set.
    XLUP_FEATURE_REFLEX  = 1u << 2,
    XLUP_FEATURE_PCL     = 1u << 3,  // Loaded by default by Streamline; tracked explicitly for latency markers.
    XLUP_FEATURE_ALL     = XLUP_FEATURE_DLSS_SR | XLUP_FEATURE_DLSS_FG | XLUP_FEATURE_REFLEX | XLUP_FEATURE_PCL,
};

// DLSS Super Resolution quality modes.
enum class xlup_quality : uint32_t {
    off = 0,
    ultra_performance,
    performance,
    balanced,
    quality,
    ultra_quality,
    dlaa,
};

// NVIDIA Reflex low-latency modes.
enum class xlup_reflex_mode : uint32_t {
    off = 0,
    low_latency,
    low_latency_boost,
};

// Resource lifetime hint passed to Streamline resource tagging.
// Per ProgrammingGuideDLSS_G.md §5.2, prefer valid_until_present to avoid extra VRAM copies;
// use only_valid_now only for transient buffers overwritten or destroyed before Present().
enum class xlup_resource_lifecycle : uint32_t {
    valid_until_present = 0,
    valid_until_evaluate,
    only_valid_now,
};

// Low-latency / PC Latency (PCL) frame markers.
enum class xlup_marker : uint32_t {
    simulation_start = 0,
    simulation_end,
    render_submit_start,
    render_submit_end,
    present_start,
    present_end,
    out_of_band_render_submit_start,
    out_of_band_render_submit_end,
    out_of_band_present_start,
    out_of_band_present_end,
    pc_latency_ping,
    trigger_flash,
};

// Optional sub-rectangle within a tagged 2D resource. Width/height == 0 means the entire resource.
struct xlup_extent {
    uint32_t left   = 0;
    uint32_t top    = 0;
    uint32_t width  = 0;
    uint32_t height = 0;
};

// Optional log sink supplied by the host application. level: 0 = info, 1 = warn, 2 = error.
// May be invoked from Streamline internal threads; implementations must be thread-safe and fast.
using xlup_log_fn = void (*)(int level, const char* msg);

struct xlup_init_info {
    ID3D12Device*       device            = nullptr;  // Required: host's native D3D12 device.
    LUID                adapter_luid      = {};       // Required: adapter LUID matching device.
    ID3D12CommandQueue* direct_queue      = nullptr;  // Optional: host's native direct queue if already created.
    const wchar_t*      streamline_dir    = nullptr;  // Folder holding sl.interposer.dll and plugins (nullptr = exe dir).
    const wchar_t*      log_data_dir      = nullptr;  // Folder for Streamline logs/data (nullptr = disable SL file log).
    uint32_t            features          = XLUP_FEATURE_ALL;
    uint32_t            application_id    = 0;        // NVIDIA App ID if the project has one (0 = use project_id).
    // Used when application_id == 0. Production Streamline refuses NGX features (DLSS) with its temporary app id;
    // the documented alternative (sl_core_types.h Preferences) is engine type + version + a project GUID.
    const char*         project_id        = "6f1c2b7e-3a54-4d0e-9b8a-5c2d7e41a9f3";  // gulfstream's own GUID.
    bool                enable_ota        = true;     // Documented default (ProgrammingGuide.md §2.2.5).
    bool                verify_signature  = true;     // Verify WinVerifyTrust + NVIDIA cert (ProgrammingGuide.md §2.1.1).
    bool                verbose_log       = false;    // Verbose Streamline logging when true.
    xlup_reflex_mode    initial_reflex    = xlup_reflex_mode::low_latency;  // Default On (ProgrammingGuideReflex.md §8.0).
    uint32_t            reflex_limit_us   = 0;        // 0 = uncapped; >0 = Reflex FPS limiter interval in microseconds.
    xlup_log_fn         log_callback      = nullptr;  // Optional; defaults to OutputDebugStringA on warn/error.
};

// Optimal render resolution returned by xlup_optimal_render_size().
struct xlup_render_size {
    uint32_t render_w        = 0;
    uint32_t render_h        = 0;
    uint32_t min_w           = 0;
    uint32_t min_h           = 0;
    uint32_t max_w           = 0;
    uint32_t max_h           = 0;
    float    sharpness       = 0.0f;
    bool     from_streamline = false;  // True if answered by slDLSSGetOptimalSettings; false if ratio fallback.
};

// Per-frame camera and projection constants.
// All 4x4 matrices are ROW-MAJOR (DirectX row-vector convention: v_out = v_in * M) and MUST NOT contain jitter.
// If clip_to_camera_view or prev_clip_to_clip are all zeros, xlup computes their inverses automatically.
// Camera basis vectors (right, up, fwd) must be orthonormal for DLSS-G Auto Scene Change Detection
// (ProgrammingGuideDLSS_G.md §20.1).
struct xlup_constants {
    float    camera_view_to_clip[16] = {};
    float    clip_to_camera_view[16] = {};  // Optional: zero-filled -> computed as inverse(camera_view_to_clip).
    float    clip_to_prev_clip[16]   = {};
    float    prev_clip_to_clip[16]   = {};  // Optional: zero-filled -> computed as inverse(clip_to_prev_clip).

    float    jitter_offset[2]        = {0.0f, 0.0f};  // Pixel-space jitter offset in [-0.5, +0.5].
    float    mvec_scale[2]           = {1.0f, 1.0f};  // Scales MV buffer values into [-1, +1] UV delta range.

    float    camera_pos[3]           = {0.0f, 0.0f, 0.0f};
    float    camera_up[3]            = {0.0f, 1.0f, 0.0f};
    float    camera_right[3]         = {1.0f, 0.0f, 0.0f};
    float    camera_fwd[3]           = {0.0f, 0.0f, 1.0f};

    float    camera_near             = 0.1f;
    float    camera_far              = 1000.0f;
    float    camera_fov_rad          = 1.04719755f;   // Vertical FOV in radians (default 60 deg).
    float    camera_aspect           = 16.0f / 9.0f;  // Width / height.
    float    mvec_invalid_value      = 0.0f;          // Only used when camera_motion_included == false.

    bool     depth_inverted          = true;          // True = reversed-Z (closer has larger depth).
    bool     camera_motion_included  = true;          // True = MVs include both camera and dynamic object motion.
    bool     motion_vectors_3d       = false;
    bool     reset                   = false;         // True on first frame or camera cut (discards temporal history).
    bool     orthographic_projection = false;
    bool     motion_vectors_dilated  = false;
    bool     motion_vectors_jittered = false;

    uint64_t frame_index             = 0;             // Frame index matching xlup_frame_begin().
};

// Inputs to DLSS Super Resolution evaluation (xlup_upscale).
// Resource states MUST match the actual D3D12 resource state on cmd_list at the point xlup_upscale() is called
// (ProgrammingGuideManualHooking.md §6.1). Streamline transitions them back to the caller's states before returning.
// color_out MUST have been created with D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS.
struct xlup_upscale_inputs {
    ID3D12Resource*       color_in         = nullptr;
    D3D12_RESOURCE_STATES color_in_state   = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent           color_in_extent  = {};

    ID3D12Resource*       depth            = nullptr;
    D3D12_RESOURCE_STATES depth_state      = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent           depth_extent     = {};

    ID3D12Resource*       motion_vectors   = nullptr;
    D3D12_RESOURCE_STATES mvec_state       = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent           mvec_extent      = {};

    ID3D12Resource*       exposure         = nullptr;  // Optional 1x1 exposure texture; nullptr forces auto_exposure.
    D3D12_RESOURCE_STATES exposure_state   = D3D12_RESOURCE_STATE_COMMON;

    ID3D12Resource*       color_out        = nullptr;
    D3D12_RESOURCE_STATES color_out_state  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    xlup_extent           color_out_extent = {};

    xlup_quality          quality          = xlup_quality::quality;
    uint32_t              output_width     = 0;
    uint32_t              output_height    = 0;
    bool                  hdr              = true;
    bool                  auto_exposure    = true;
    float                 pre_exposure     = 1.0f;
    float                 exposure_scale   = 1.0f;
    bool                  alpha_upscaling  = false;
};

// Inputs tagged globally for DLSS Frame Generation (consumed during Present).
// Resource states for valid_until_present resources MUST be the state valid when xlup_present() runs;
// resource states for only_valid_now resources MUST be the state valid on cmd_list right now
// (ProgrammingGuideDLSS_G.md §5.2).
struct xlup_fg_inputs {
    ID3D12Resource*         hudless_color     = nullptr;
    D3D12_RESOURCE_STATES   hudless_state     = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent             hudless_extent    = {};
    xlup_resource_lifecycle hudless_lifecycle = xlup_resource_lifecycle::valid_until_present;

    ID3D12Resource*         depth             = nullptr;
    D3D12_RESOURCE_STATES   depth_state       = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent             depth_extent      = {};
    xlup_resource_lifecycle depth_lifecycle   = xlup_resource_lifecycle::valid_until_present;

    ID3D12Resource*         motion_vectors    = nullptr;
    D3D12_RESOURCE_STATES   mvec_state        = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent             mvec_extent       = {};
    xlup_resource_lifecycle mvec_lifecycle    = xlup_resource_lifecycle::valid_until_present;

    ID3D12Resource*         ui_color_alpha    = nullptr;  // Optional: pre-multiplied RGB + high-precision alpha (not R10G10B10A2).
    D3D12_RESOURCE_STATES   ui_state          = D3D12_RESOURCE_STATE_COMMON;
    xlup_extent             ui_extent         = {};
    xlup_resource_lifecycle ui_lifecycle      = xlup_resource_lifecycle::valid_until_present;

    ID3D12Resource*         backbuffer        = nullptr;  // Optional: only needed to pass subrect or explicit backbuffer tag.
    D3D12_RESOURCE_STATES   backbuffer_state  = D3D12_RESOURCE_STATE_PRESENT;
    xlup_extent             backbuffer_extent = {};
};

// Per-feature status and diagnostic info.
struct xlup_feature_status {
    bool     requested   = false;
    bool     supported   = false;  // Supported on adapter (slIsFeatureSupported before device init).
    bool     available   = false;  // Loaded and initialized on the active D3D12 device.
    bool     enabled     = false;  // Currently active (e.g. DLSS SR mode != off, FG on, Reflex mode != off).
    int32_t  result_code = 0;      // Last sl::Result cast to int32_t (0 == eOk).
    char     reason[128] = {};     // Human-readable reason if unavailable, or "OK".
    char     sl_ver[32]  = {};     // Streamline plugin version string.
    char     ngx_ver[32] = {};     // NGX model/runtime version string (if applicable).
};

// Snapshot of module status, frame counts, Reflex timings, and error diagnostics.
struct xlup_stats {
    bool                initialized = false;
    bool                signature_verified = false;
    xlup_feature_status dlss_sr = {};
    xlup_feature_status dlss_fg = {};
    xlup_feature_status reflex  = {};
    xlup_feature_status pcl     = {};

    // DLSS Super Resolution telemetry.
    uint64_t dlss_estimated_vram_bytes = 0;
    uint64_t dlss_eval_count           = 0;

    // DLSS Frame Generation telemetry (populated from sl::DLSSGState on each xlup_present()).
    uint32_t fg_status                  = 0;      // sl::DLSSGStatus bitmask (0 == eOk).
    uint32_t fg_min_width_or_height     = 0;
    uint32_t fg_max_generated_frames    = 0;
    bool     fg_vsync_supported         = false;
    bool     fg_dynamic_mfg_supported   = false;
    bool     fg_swapchain_hooked        = false;  // True when swapchain was created via xlup_create_swapchain_for_hwnd.
    uint64_t real_frames_presented      = 0;      // Number of xlup_present() calls completed.
    uint64_t generated_frames_presented = 0;      // Interpolated frames presented (total - real).
    uint64_t total_frames_presented     = 0;      // Sum of sl::DLSSGState::numFramesActuallyPresented.
    HRESULT  fg_last_api_error_hr       = S_OK;   // Last async DXGI error reported via DLSSGOptions::onErrorCallback.

    // Reflex / PCL telemetry (populated from sl::ReflexState when latencyReportAvailable is true).
    bool     reflex_low_latency_available  = false;
    bool     reflex_latency_report_valid   = false;
    bool     reflex_flash_driver_controlled = false;
    uint32_t pcl_stats_window_message      = 0;
    uint64_t reflex_sim_us                 = 0;
    uint64_t reflex_render_submit_us       = 0;
    uint64_t reflex_present_us             = 0;
    uint64_t reflex_driver_us              = 0;
    uint64_t reflex_os_queue_us            = 0;
    uint32_t reflex_gpu_active_us          = 0;
    uint32_t reflex_gpu_frame_us           = 0;
    uint64_t reflex_total_pc_latency_us    = 0;

    // Error tracking.
    uint64_t total_errors          = 0;
    char     last_error[256]       = {};
    char     last_sl_log_error[256] = {};
};

// -------------------------------------------------------------------------------------------------
// Lifecycle (main/render thread; NOT thread-safe)
// -------------------------------------------------------------------------------------------------

// Loads Streamline (verifying signature if requested), initializes manual hooking, binds the native
// D3D12 device, checks per-feature support, and resolves feature functions.
// Returns false only if Streamline failed to initialize or zero requested features are available.
XLUP_API bool xlup_init(const xlup_init_info& info);

// Releases Streamline feature resources, proxy interfaces, calls slShutdown(), and unloads Streamline.
// Must be called AFTER GPU idle and BEFORE destroying the host D3D12 device / DXGI factory
// (ProgrammingGuideManualHooking.md §3.0).
XLUP_API void xlup_shutdown();

// Thread-safe snapshot of feature availability, counters, Reflex timings, and last errors.
XLUP_API void xlup_get_stats(xlup_stats* out);

// -------------------------------------------------------------------------------------------------
// Manual Hooking: Command Queue & Swap Chain (render/present thread; NOT thread-safe)
// -------------------------------------------------------------------------------------------------

// Optional helper for eID3D12Device_CreateCommandQueue (sl_hooks.h).
// Creates the command queue through Streamline's device proxy, records the proxy internally, and
// returns the NATIVE ID3D12CommandQueue to the caller (via slGetNativeInterface).
XLUP_API HRESULT xlup_create_command_queue(const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out_native_queue);

// Recommended swap-chain creation path for DLSS-G (eIDXGIFactory_CreateSwapChainForHwnd, sl_hooks.h).
// Upgrades factory temporarily to a Streamline proxy so DLSS-G can attach during CreateSwapChainForHwnd,
// keeps the Streamline swap-chain proxy inside xlup, and returns the NATIVE IDXGISwapChain1* to the caller.
// Note: when DLSS-G is active, the host MUST call xlup_swapchain_get_buffer,
// xlup_swapchain_get_current_back_buffer_index, xlup_swapchain_resize_buffers, and xlup_present
// so Streamline's swap-chain hooks execute.
XLUP_API HRESULT xlup_create_swapchain_for_hwnd(
    IDXGIFactory2*                       factory,
    ID3D12CommandQueue*                  direct_queue,
    HWND                                 hwnd,
    const DXGI_SWAP_CHAIN_DESC1*         desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc,
    IDXGIOutput*                         restrict_output,
    IDXGISwapChain1**                    out_native_swapchain);

// Registers a swap chain with xlup.
// - If swapchain was created via xlup_create_swapchain_for_hwnd(), this records/refreshes its desc.
// - If swapchain was created directly by the host without xlup_create_swapchain_for_hwnd(), this calls
//   slUpgradeInterface() so presentCommon() and ResizeBuffers hooks still run (required by Manual
//   Hooking guide §2.0), and logs a warning that DLSS-G cannot attach without factory interception.
XLUP_API void xlup_swapchain_created(IDXGISwapChain* swapchain);

// Call BEFORE IDXGISwapChain::ResizeBuffers (or fullscreen/window mode transitions).
// Suspends DLSS-G (retaining resources) and clears all global Streamline resource tags to null so
// Streamline releases references to swap-chain and render buffers (ProgrammingGuideDLSS_G.md §12.0).
XLUP_API void xlup_swapchain_resizing();

// Call AFTER IDXGISwapChain::ResizeBuffers succeeds.
// Updates cached swap-chain dimensions/format and restores DLSS-G if it was active before resize.
XLUP_API void xlup_swapchain_resized(uint32_t width, uint32_t height, uint32_t buffer_count, DXGI_FORMAT format);

// Call BEFORE releasing the host's swap chain (and after GPU idle) so xlup drops its proxy reference.
XLUP_API void xlup_swapchain_destroying();

// Hooked swap-chain wrappers covering all mandatory IDXGISwapChain hooks in sl_hooks.h:
//   eIDXGISwapChain_GetBuffer, eIDXGISwapChain_GetCurrentBackBufferIndex, eIDXGISwapChain_GetDesc,
//   eIDXGISwapChain_ResizeBuffers, eIDXGISwapChain_ResizeBuffers1, eIDXGISwapChain_SetFullscreenState,
//   eIDXGISwapChain_Present, eIDXGISwapChain_Present1.
// If Streamline is inactive or has no proxy, each forwards directly to the passed native swapchain.
XLUP_API HRESULT xlup_swapchain_get_buffer(IDXGISwapChain* swapchain, UINT buffer, REFIID riid, void** pp_surface);
XLUP_API UINT    xlup_swapchain_get_current_back_buffer_index(IDXGISwapChain* swapchain);
XLUP_API HRESULT xlup_swapchain_get_desc(IDXGISwapChain* swapchain, DXGI_SWAP_CHAIN_DESC* desc);
XLUP_API HRESULT xlup_swapchain_resize_buffers(IDXGISwapChain* swapchain, UINT buffer_count, UINT width, UINT height,
                                               DXGI_FORMAT new_format, UINT swapchain_flags);
XLUP_API HRESULT xlup_swapchain_resize_buffers1(IDXGISwapChain3* swapchain, UINT buffer_count, UINT width, UINT height,
                                                DXGI_FORMAT format, UINT swapchain_flags,
                                                const UINT* creation_node_mask, IUnknown* const* present_queues);
XLUP_API HRESULT xlup_swapchain_set_fullscreen_state(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* target);

// Presents via Streamline's proxy swap chain (executing DLSS-G and sl.common's presentCommon()).
// Also polls slDLSSGGetState(vp, state, nullptr) for frame counts and runtime error handling, and
// refreshes Reflex timing stats.
XLUP_API HRESULT xlup_present(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags);
XLUP_API HRESULT xlup_present1(IDXGISwapChain1* swapchain, UINT sync_interval, UINT flags,
                               const DXGI_PRESENT_PARAMETERS* present_params);

// -------------------------------------------------------------------------------------------------
// Per-frame API
// -------------------------------------------------------------------------------------------------

// Begins a new frame: acquires Streamline's FrameToken for frame_index and invokes slReflexSleep()
// (always called when Reflex is supported, even if Reflex Low Latency mode is Off, per
// ProgrammingGuideReflex.md §4.0). Call on the simulation/main thread before simulation_start.
XLUP_API bool xlup_frame_begin(uint64_t frame_index);

// Emits a Reflex/PCL latency marker for the current frame (thread-safe).
// Required sequence per frame: simulation_start -> simulation_end -> render_submit_start ->
// render_submit_end -> present_start -> present_end.
XLUP_API void xlup_set_marker(xlup_marker marker);

// Convenience helpers for the six standard per-frame markers (thread-safe).
inline void xlup_marker_sim_start()           { xlup_set_marker(xlup_marker::simulation_start); }
inline void xlup_marker_sim_end()             { xlup_set_marker(xlup_marker::simulation_end); }
inline void xlup_marker_render_submit_start() { xlup_set_marker(xlup_marker::render_submit_start); }
inline void xlup_marker_render_submit_end()   { xlup_set_marker(xlup_marker::render_submit_end); }
inline void xlup_marker_present_start()       { xlup_set_marker(xlup_marker::present_start); }
inline void xlup_marker_present_end()         { xlup_set_marker(xlup_marker::present_end); }

// Call from the window procedure (WndProc) to forward PCL latency ping messages (thread-safe).
// Returns true if msg matched pclState.statsWindowMessage and ePCLatencyPing was emitted.
XLUP_API bool xlup_handle_window_message(UINT msg);

// Changes Reflex mode and optional FPS cap (frame_limit_us == 0 disables cap). Render/main thread.
XLUP_API bool xlup_set_reflex_mode(xlup_reflex_mode mode, uint32_t frame_limit_us = 0);

// Uploads common camera/projection constants for the current frame. Call ONCE per frame as early
// as possible (ProgrammingGuideDLSS_G.md §7.0 & §17.0). Thread-safe.
XLUP_API bool xlup_set_constants(const xlup_constants& constants);

// Evaluates DLSS Super Resolution on cmd_list using local resource tags (preserving global DLSS-G tags).
// Render thread only; NOT thread-safe.
// IMPORTANT (ProgrammingGuideManualHooking.md §7.0): the caller MUST restore its D3D12 command list
// state (descriptor heaps, root signature, root arguments, PSO) immediately after xlup_upscale() returns.
XLUP_API bool xlup_upscale(ID3D12GraphicsCommandList* cmd_list, const xlup_upscale_inputs& inputs);

// Globally tags HUD-less color, depth, motion vectors, optional UI color+alpha, and optional backbuffer
// for DLSS Frame Generation via slSetTagForFrame(). Render thread.
XLUP_API bool xlup_tag_for_frame_generation(ID3D12GraphicsCommandList* cmd_list, const xlup_fg_inputs& inputs);

// Clears all global DLSS-G resource tags to null (use during menus, loading, cutscenes, or before resize;
// ProgrammingGuideDLSS_G.md §5.2 & §17.0). Render/present thread.
XLUP_API void xlup_clear_frame_generation_tags();

// Toggles DLSS Frame Generation on/off via slDLSSGSetOptions() (retaining resources when off to avoid
// stutter per ProgrammingGuideDLSS_G.md §6.4). Call on the presenting thread; takes effect on next Present().
XLUP_API bool xlup_set_frame_generation(bool on);

// Permanently loads or unloads the DLSS-G plugin (slSetFeatureLoaded) to avoid offscreen-copy overhead
// when FG is turned off long-term (ProgrammingGuideDLSS_G.md §18.0).
// Caller MUST flush GPU, destroy swapchain, call this, then recreate swapchain via xlup_create_swapchain_for_hwnd().
XLUP_API bool xlup_set_frame_generation_loaded(bool loaded);

// -------------------------------------------------------------------------------------------------
// Resolution & Jitter Helpers
// -------------------------------------------------------------------------------------------------

// Queries optimal render resolution for output_w x output_h and quality via slDLSSGetOptimalSettings()
// (ProgrammingGuideDLSS.md §3.0). Falls back to standard DLSS scale ratios if DLSS SR is unavailable.
// Main/render thread (NOT thread-safe when calling into Streamline).
XLUP_API bool xlup_optimal_render_size(uint32_t output_w, uint32_t output_h, xlup_quality quality,
                                       xlup_render_size* out);

// Returns recommended Halton(2, 3) jitter phase count for the render-to-output scale ratio:
// ceil(8 * (output_width / render_width)^2), minimum 8 (NVIDIA DLSS Programming Guide §3.4).
// Pure function, thread-safe.
XLUP_API uint32_t xlup_jitter_phase_count(uint32_t render_width, uint32_t output_width);

// Computes pixel-space Halton(2, 3) jitter offset in [-0.5, +0.5] for frame_index (1-based Halton index
// wrapped modulo phase_count). Pure function, thread-safe.
XLUP_API void xlup_jitter_offset(uint64_t frame_index, uint32_t phase_count, float* out_x, float* out_y);
