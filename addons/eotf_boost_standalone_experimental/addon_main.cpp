// ============================================================================
// FO32U2P_EOTF_PreFG.addon64 — Universal DX12 + DX11 Pre-Frame-Gen ReShade Add-on
// ============================================================================
// Calibrated for Gigabyte AORUS FO32U2P (Peak 1000, Firmware F06) using the
// single canonical HLSL core shared with shaders/EOTF_Boost_FO32U2P_F06_v3.fx.
//   - Runs 1x per native rendered frame BEFORE DLSS/FSR Frame Generation when a
//     full-resolution HDR proxy backbuffer ring is detected (Fix #2 guards
//     scRGB mid-frame async-compute buffers against false locking).
//   - Supports DX12 (signed SM6.0 DXIL + root/heap state preservation) and DX11
//     (SM5.0 DXBC + native ID3D11DeviceContext CS state save/restore).
//   - Fix #1: Clean ReShade "Before" and "After" HDR screenshots under 3x/4x MFG
//     & SaveBeforeShot=1 via a 2-slot un-boosted io.src ring + per-queue GPU fences.
//   - Runs alongside ReShade .fx shaders without auto-disabling them, and
//     persists settings per active ReShade preset.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
#define IMGUI_DISABLE_OBSOLETE_FUNCTIONS
#endif
#ifndef ImTextureID
#define ImTextureID ImU64
#endif
#include <imgui.h>
#include <reshade.hpp>

#include "generated_shaders.hpp"
#include "fo32u2p_eotf_runtime.hpp"
#include "fo32u2p_prefg_engine.hpp"
#include "fo32u2p_ui_i18n.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace reshade::api;
using fo32_i18n::Tr;

namespace fo32_prefg_internal {

static constexpr const char *kConfigSection = "FO32U2P_EOTF_PreFG";
static constexpr const char *kOverlayTitle  = "FO32U2P HDR Brightness Boost (Pre-FG)";

// ============================================================================
// 1. Add-on Settings & Shared Constant Buffer Layout (from fo32u2p_eotf_runtime.hpp)
// ============================================================================

using AddonCB     = fo32_runtime::EotfAddonCB;
using AddonConfig = fo32_runtime::EotfConfig;
static constexpr AddonConfig kDefaults = fo32_runtime::kEotfBaseDefaults;

std::mutex g_cfg_mutex;
AddonConfig g_cfg = kDefaults;
std::string g_loaded_preset_path;
std::atomic<bool> g_is_d3d12_fast{ false };
std::atomic<bool> g_addon_active_fast{ true };
std::atomic<int>  g_hook_timing_fast{ 0 };
std::atomic<int>  g_hdr_input_mode_fast{ 0 };
std::atomic<bool> g_enhanced_barriers_detected{ false };
std::atomic<uint64_t> g_tracking_epoch{ 1 };
std::atomic<uint64_t> g_eotf_settings_gen{ 1 };
std::atomic<uint64_t> g_exec_batch_seq{ 1 };

inline bool IsD3D12Device(device *dev) {
    return dev != nullptr && dev->get_api() == device_api::d3d12;
}

// Hotkey runtime state (canonical echo-deduplicated dual-edge tracker from fo32_runtime)
std::atomic<int64_t> g_hotkey_active_until_ms{ 0 };
fo32_runtime::HotkeyEdgeTracker g_hk_eotf_tracker{};
std::atomic<bool> g_overlay_open{ false };
std::atomic<bool> g_overlay_text_input_active{ false };
std::atomic<bool> g_overlay_text_tracker_registered{ false };

void OnTrackOverlayTextInput(effect_runtime *runtime);
void SetOverlayTextTrackerRegistered(bool want);

// ============================================================================
// 2. Preset-First Atomic INI Persistence (delegated to fo32_runtime)
// ============================================================================

using fo32_runtime::AtomicUpdateIniSection;
using fo32_runtime::CheckD3D12TypedUavLoadSupport;
using fo32_runtime::DetectSwapchainInputMode;
using fo32_runtime::GetPresetPathString;
using fo32_runtime::IsSwapchainHdrFormat;
using fo32_runtime::NormalizeColorViewFormat;
using fo32_runtime::ReadIniSectionFromFile;

void ResetPreFgCycleOnSettingTransition(bool timing_changed, bool allow_unlocked_fallback);

struct PendingSettingsSave {
    std::string                                      preset_path;
    std::vector<std::pair<std::string, std::string>> pairs;
    bool                                             reset_prefg_cycle       = false;
    bool                                             timing_changed          = false;
    bool                                             allow_unlocked_fallback = false;
};

void DispatchPendingSettingsSave(PendingSettingsSave &&job, bool coalesce_drag) {
    if (job.reset_prefg_cycle)
        ResetPreFgCycleOnSettingTransition(job.timing_changed, job.allow_unlocked_fallback);
    if (!job.preset_path.empty()) {
        fo32_runtime::EnqueueAtomicIniSectionAsync(job.preset_path, kConfigSection, job.pairs, coalesce_drag);
    } else {
        for (const auto &kv : job.pairs)
            reshade::set_config_value(nullptr, kConfigSection, kv.first.c_str(), kv.second.c_str());
    }
}

void RefreshFastAtomicsLocked() {
    const bool prev_tracking =
        g_addon_active_fast.load(std::memory_order_relaxed) &&
        (g_hook_timing_fast.load(std::memory_order_relaxed) == 0);
    const bool new_active = fo32_runtime::ComputeEotfNeed(g_cfg);
    const int  new_timing = g_cfg.hook_timing;
    g_addon_active_fast.store(new_active, std::memory_order_release);
    g_hook_timing_fast.store(new_timing, std::memory_order_release);
    g_hdr_input_mode_fast.store(g_cfg.hdr_input_mode, std::memory_order_release);
    const bool now_tracking = new_active && (new_timing == 0);
    if (prev_tracking != now_tracking)
        g_tracking_epoch.fetch_add(1, std::memory_order_acq_rel);
}

void LoadSettings(effect_runtime *runtime) {
    bool reset_prefg_cycle       = false;
    bool timing_changed          = false;
    bool allow_unlocked_fallback = false;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        const AddonConfig prev_cfg = g_cfg;
        const bool prev_active = fo32_runtime::ComputeEotfNeed(prev_cfg);
        const int  prev_timing = prev_cfg.hook_timing;
        AddonConfig loaded = kDefaults;
        const auto pairs = fo32_runtime::SerializeEotfConfigPairs(kDefaults);

        // 1. Seed defaults from ReShade.ini [FO32U2P_EOTF_PreFG] (optional fallback)
        for (const auto &kv : pairs) {
            char buf[128] = {};
            size_t sz = sizeof(buf);
            if (reshade::get_config_value(nullptr, kConfigSection, kv.first.c_str(), buf, &sz))
                fo32_runtime::ApplyEotfKeyValue(kv.first, buf, loaded);
        }

        // 2. Preset file ALWAYS overrides global INI (never overwriting preset silently)
        const std::string preset_path = GetPresetPathString(runtime);
        if (!preset_path.empty()) {
            const auto preset_map = ReadIniSectionFromFile(preset_path, kConfigSection);
            for (const auto &kv : preset_map)
                fo32_runtime::ApplyEotfKeyValue(kv.first, kv.second, loaded);
            g_loaded_preset_path = preset_path;
        } else {
            g_loaded_preset_path.clear();
        }

        if (loaded.hook_timing != 0 && loaded.hook_timing != 1)
            loaded.hook_timing = 0; // Map WuWa Before-HUD (2) or unknown values to fast Automatic (Pre-FG)
        g_cfg = loaded;
        const bool new_active = fo32_runtime::ComputeEotfNeed(g_cfg);
        const int  new_timing = g_cfg.hook_timing;
        timing_changed = (prev_timing != new_timing);
        reset_prefg_cycle = (!prev_active && new_active) || timing_changed;
        allow_unlocked_fallback = (new_timing == 0);
        if (!fo32_runtime::EotfRenderSettingsEqual(prev_cfg, g_cfg))
            g_eotf_settings_gen.fetch_add(1, std::memory_order_release);
        RefreshFastAtomicsLocked();
    }
    if (reset_prefg_cycle)
        ResetPreFgCycleOnSettingTransition(timing_changed, allow_unlocked_fallback);
}

PendingSettingsSave PrepareSaveSettingsLocked(effect_runtime *runtime, const AddonConfig &prev_cfg) {
    if (!fo32_runtime::EotfRenderSettingsEqual(prev_cfg, g_cfg))
        g_eotf_settings_gen.fetch_add(1, std::memory_order_release);
    RefreshFastAtomicsLocked();
    PendingSettingsSave job{};
    job.preset_path = GetPresetPathString(runtime);
    job.pairs = fo32_runtime::SerializeEotfConfigPairs(g_cfg);
    const bool prev_active = fo32_runtime::ComputeEotfNeed(prev_cfg);
    const int  prev_timing = prev_cfg.hook_timing;
    const bool new_active = fo32_runtime::ComputeEotfNeed(g_cfg);
    const int  new_timing = g_cfg.hook_timing;
    job.timing_changed = (prev_timing != new_timing);
    job.reset_prefg_cycle = (!prev_active && new_active) || job.timing_changed;
    job.allow_unlocked_fallback = (new_timing == 0);
    return job;
}

// ============================================================================
// 3. Screenshot Hotkey & Deferred Clean-Frame Capture State (Fix #1)
// ============================================================================

fo32_runtime::DeferredScreenshotController g_shot_ctrl;

void OnSuppressScreenshotOverlay(effect_runtime *runtime);

// ============================================================================
// 4. GPU Resource Helpers & Pipeline State
// ============================================================================

thread_local bool t_in_addon_dispatch = false;

struct ScopedAddonDispatch {
    bool prev;
    ScopedAddonDispatch() noexcept : prev(t_in_addon_dispatch) { t_in_addon_dispatch = true; }
    ~ScopedAddonDispatch() noexcept { t_in_addon_dispatch = prev; }
};

struct Tex2D {
    resource      res{ 0 };
    resource_view srv{ 0 };
    resource_view uav{ 0 };
    uint32_t      width  = 0;
    uint32_t      height = 0;
    format        fmt    = format::unknown;
    bool          valid() const { return res.handle != 0; }
};

struct QueueFenceState {
    device        *dev        = nullptr;
    command_queue *api_queue  = nullptr; // Live command_queue*; removed in OnDestroyCommandQueue
    uint64_t       native_key = 0;       // ID3D12CommandQueue* (or command_queue* fallback)
    uint64_t       token      = 0;       // Monotonic non-zero ID (prevents ABA pointer reuse)
    fence          f{ 0 };               // Per-queue ReShade fence (ID3D12Fence* on D3D12)
    uint64_t       next_val   = 0;       // Monotonic signal value strictly for this queue
    uint64_t       ts_freq    = 0;       // Cached timestamp frequency for this queue
};

struct RetiredFenceReq {
    uint64_t queue_token = 0; // Matches QueueFenceState::token (absent => queue drained & destroyed)
    uint64_t target_val  = 0;
};

struct RetiredGpuObject {
    resource                              res{ 0 };
    resource_view                         srv{ 0 };
    resource_view                         uav{ 0 };
    int                                   grace_native_eofs_left = 2; // Native EOFs (not raw MFG Presents) before stamping fences
    std::chrono::steady_clock::time_point retire_tp{};                // FG-independent wall-clock grace floor
    bool                                  fences_stamped         = false;
    std::vector<RetiredFenceReq>          wait_fences;                // Must clear every active exec + present queue fence
};

void DestroyTex(device *dev, Tex2D &t) {
    ScopedAddonDispatch guard;
    if (dev) {
        if (t.srv.handle) dev->destroy_resource_view(t.srv);
        if (t.uav.handle) dev->destroy_resource_view(t.uav);
        if (t.res.handle) dev->destroy_resource(t.res);
    }
    t.srv = { 0 };
    t.uav = { 0 };
    t.res = { 0 };
    t.width = 0;
    t.height = 0;
    t.fmt = format::unknown;
}

bool CreateTex(device *dev, uint32_t w, uint32_t h, format fmt, resource_usage usage,
               resource_usage initial_state, bool want_srv, bool want_uav, Tex2D &out_tex,
               const char *dbg_name = nullptr) {
    ScopedAddonDispatch guard;
    DestroyTex(dev, out_tex);
    if (!dev || w == 0 || h == 0) return false;

    resource_desc desc(w, h, 1, 1, fmt, 1, memory_heap::default_, usage);
    if (!dev->create_resource(desc, nullptr, initial_state, &out_tex.res))
        return false;
    if (dbg_name)
        dev->set_resource_name(out_tex.res, dbg_name);

    if (want_srv) {
        if (!dev->create_resource_view(out_tex.res, resource_usage::shader_resource,
                                       resource_view_desc(fmt), &out_tex.srv)) {
            DestroyTex(dev, out_tex);
            return false;
        }
    }
    if (want_uav) {
        if (!dev->create_resource_view(out_tex.res, resource_usage::unordered_access,
                                       resource_view_desc(fmt), &out_tex.uav)) {
            DestroyTex(dev, out_tex);
            return false;
        }
    }
    out_tex.width  = w;
    out_tex.height = h;
    out_tex.fmt    = fmt;
    return true;
}

struct StageGpu {
    pipeline_layout layout{ 0 };
    pipeline        pipe{ 0 };
};

struct IoRingResources {
    Tex2D    src[2];       // 2-slot un-boosted native frame capture ring
    Tex2D    out_boost;    // Dedicated boosted UAV output target
    Tex2D    shot_backup;  // Lazy deferred-screenshot backup (Present-thread only; isolated from render-thread out_boost)
    Tex2D    inv_src;      // Lazy inverse-strip screenshot input (Present-thread only; matches bb_norm, never clobbers io.src[0])
    Tex2D    inv_out;      // Lazy inverse-strip screenshot UAV output (Present-thread only; matches bb_norm, never clobbers io.out_boost)
    uint32_t width  = 0;
    uint32_t height = 0;
    format   fmt    = format::unknown;

    int      last_captured_slot        = -1;
    int      next_capture_slot         = 0;
    uint64_t slot_fence_token[2]       = { 0, 0 };
    uint64_t slot_fence_val[2]         = { 0, 0 };
    bool     slot_needs_post_signal[2] = { false, false };
    uint64_t slot_reader_token[2]      = { 0, 0 };
    uint64_t slot_reader_val[2]        = { 0, 0 };
    bool     slot_valid[2]             = { false, false };
};

struct GpuState {
    std::mutex mutex;
    bool       initialized           = false;
    bool       init_failed           = false;
    bool       is_d3d12              = false;
    bool       d3d12_typed_uav_load  = false;
    device    *dev                   = nullptr;

    StageGpu st_setup;
    StageGpu st_build;
    StageGpu st_solve;
    StageGpu st_hl_h;
    StageGpu st_hl_v;
    StageGpu st_main;
    StageGpu st_main_inplace;
    StageGpu st_inv_shot;

    // Optional D3D12 SM6.0 specialized pipelines sharing st_hl_h / st_main / st_main_inplace layouts
    pipeline pipe_hl_h_pq{ 0 };
    pipeline pipe_hl_h_scrgb{ 0 };
    pipeline pipe_main_pq_clean{ 0 };
    pipeline pipe_main_scrgb_clean{ 0 };
    pipeline pipe_main_ip_pq_fast{ 0 };
    pipeline pipe_main_ip_pq_full{ 0 };
    pipeline pipe_main_ip_scrgb_fast{ 0 };
    pipeline pipe_main_ip_scrgb_full{ 0 };

    sampler  smp_point{ 0 };
    sampler  smp_linear{ 0 };

    static constexpr uint32_t kTsSlots = 8;

    // Per-queue synchronization fences keyed by ID3D12CommandQueue* (strictly non-blocking; ZERO queue->wait())
    std::unordered_map<uint64_t, QueueFenceState> queue_fences;
    uint64_t next_queue_token               = 1;
    uint64_t last_writer_queue_token        = 0;
    uint64_t last_writer_fence_val          = 0;
    bool     writer_queue_needs_post_signal = false;
    uint64_t pending_post_signal_arm_seq    = 0;
    uint64_t last_present_queue_token       = 0;
    uint64_t last_worker_queue_token        = 0;
    std::atomic<bool> any_post_submit_pending{ false };
    int      presents_since_retire_eof      = 0;
    std::array<std::atomic<uint64_t>, 16> known_exec_queue_keys{};
    std::chrono::steady_clock::time_point idle_since{};
    bool     idle_timer_armed               = false;
    std::chrono::steady_clock::time_point shot_buf_idle_since{};
    bool     shot_buf_idle_timer_armed      = false;
    uint64_t last_applied_eotf_settings_gen = 0;
    uint64_t last_dxgi_output_probe_ms      = 0;

    bool IsKnownExecQueueKey(uint64_t key) const {
        if (key == 0) return false;
        for (const auto &slot : known_exec_queue_keys) {
            if (slot.load(std::memory_order_acquire) == key)
                return true;
        }
        return false;
    }

    void AddKnownExecQueueKey(uint64_t key) {
        if (key == 0) return;
        for (auto &slot : known_exec_queue_keys) {
            if (slot.load(std::memory_order_relaxed) == key)
                return;
        }
        for (auto &slot : known_exec_queue_keys) {
            uint64_t expected = 0;
            if (slot.compare_exchange_strong(expected, key, std::memory_order_release, std::memory_order_relaxed))
                return;
        }
    }

    void ClearKnownExecQueueKey(uint64_t key) {
        if (key == 0) return;
        for (auto &slot : known_exec_queue_keys) {
            if (slot.load(std::memory_order_relaxed) == key)
                slot.store(0, std::memory_order_release);
        }
    }

    void ClearAllKnownExecQueueKeys() {
        for (auto &slot : known_exec_queue_keys)
            slot.store(0, std::memory_order_release);
    }

    // Optional D3D12 hardware timestamp telemetry (non-blocking ring, per-queue fenced)
    query_heap ts_heap{ 0 };
    resource   ts_readback{ 0 };
    uint64_t   ts_fence_token[kTsSlots]{};
    uint64_t   ts_fence_val[kTsSlots]{};
    bool       ts_in_flight[kTsSlots]{};
    bool       ts_needs_post_signal[kTsSlots]{};
    uint32_t   ts_next_slot       = 0;
    int        last_imm_src_slot  = -1;
    int        last_imm_ts_slot   = -1;
    bool       last_imm_gpu_write = false;

    // Cached SRVs/UAVs for zero-copy normal-frame reads & D3D12 in-place typed-UAV writes
    static constexpr size_t kMaxFastTargetCache = 64;
    std::unordered_map<uint64_t, resource_view> target_srv_cache;
    std::unordered_map<uint64_t, resource_view> target_uav_cache;
    std::atomic<bool>     has_target_views{ false };
    std::atomic<uint32_t> target_cache_seq{ 0 };
    std::atomic<uint32_t> target_cache_count{ 0 };
    std::atomic<bool>     target_cache_overflow{ false };
    std::array<std::atomic<uint64_t>, kMaxFastTargetCache> target_cache_handles{};

    void RefreshTargetCacheFastLocked() {
        target_cache_seq.fetch_add(1, std::memory_order_release);
        uint32_t n = 0;
        bool overflow = false;
        auto push_h = [&](uint64_t h) {
            for (uint32_t i = 0; i < n; ++i)
                if (target_cache_handles[i].load(std::memory_order_relaxed) == h) return;
            if (n < kMaxFastTargetCache)
                target_cache_handles[n++].store(h, std::memory_order_relaxed);
            else
                overflow = true;
        };
        for (const auto &kv : target_srv_cache) push_h(kv.first);
        for (const auto &kv : target_uav_cache) push_h(kv.first);
        target_cache_overflow.store(overflow, std::memory_order_relaxed);
        target_cache_count.store(n, std::memory_order_relaxed);
        has_target_views.store(n > 0 || overflow, std::memory_order_relaxed);
        target_cache_seq.fetch_add(1, std::memory_order_release);
    }

    bool MayHaveTargetViewFast(uint64_t h) const {
        if (!h || !has_target_views.load(std::memory_order_relaxed))
            return false;
        const uint32_t s1 = target_cache_seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0 || target_cache_overflow.load(std::memory_order_relaxed))
            return true;
        const uint32_t n = target_cache_count.load(std::memory_order_relaxed);
        bool found = false;
        for (uint32_t i = 0; i < n && i < kMaxFastTargetCache; ++i) {
            if (target_cache_handles[i].load(std::memory_order_relaxed) == h) {
                found = true;
                break;
            }
        }
        const uint32_t s2 = target_cache_seq.load(std::memory_order_acquire);
        return found || (s1 != s2);
    }

    // Persistent 1D/small textures
    bool     persistent_ready = false;
    Tex2D    tex_apl;
    Tex2D    tex_boost_params;
    Tex2D    tex_apl_instant;
    Tex2D    tex_apl_prev;
    Tex2D    tex_fast_pq_nits;
    Tex2D    tex_pq_frame_nits;
    Tex2D    tex_pq_frame_boost;
    Tex2D    tex_apl_clock;
    Tex2D    tex_neural_prev;
    Tex2D    tex_neural_clock;
    Tex2D    tex_neural_state;

    // Resolution-dependent persistent textures & I/O ring
    uint32_t res_w = 0;
    uint32_t res_h = 0;
    Tex2D    tex_row_hist_count;
    Tex2D    tex_row_hist_offset10;
    Tex2D    tex_row_hist_max_nits;
    Tex2D    tex_row_meta;
    Tex2D    tex_hlpq_a;
    Tex2D    tex_hlpq_b;

    IoRingResources io;

    // Fenced D3D12 deferred-retirement queue (eliminates unfenced mid-frame destroy on resize/format recreation)
    std::vector<RetiredGpuObject> retired_queue;

    // Live diagnostics for status overlay
    std::atomic<uint32_t>   bb_width{ 0 };
    std::atomic<uint32_t>   bb_height{ 0 };
    std::atomic<uint32_t>   bb_format{ static_cast<uint32_t>(format::unknown) };
    std::atomic<int>        bb_color_space{ static_cast<int>(color_space::unknown) };
    std::atomic<int>        dxgi_output_cs_fallback{ static_cast<int>(color_space::unknown) };
    std::atomic<int>        last_effective_mode{ 3 };
    std::atomic<bool>       bb_supports_srv{ false };
    std::atomic<bool>       bb_supports_uav{ false };
    std::atomic<bool>       running_prefg{ false };
    std::atomic<uint32_t>   boost_count_win{ 0 };
    std::atomic<uint32_t>   present_count_win{ 0 };
    std::atomic<float>      ui_boosts_per_sec{ 0.0f };
    std::atomic<float>      ui_presents_per_sec{ 0.0f };
    std::atomic<float>      ui_gpu_pass_ms{ -1.0f };
    uint64_t                rate_window_start_ms = 0;
    std::string             status_note = "Waiting for swapchain...";

    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
};

GpuState g_gpu;
std::atomic<device *>         g_primary_device{ nullptr };
std::atomic<swapchain *>      g_primary_swapchain{ nullptr };
std::atomic<command_queue *>  g_queue{ nullptr };
std::atomic<effect_runtime *> g_runtime{ nullptr };
std::atomic<void *>           g_main_hwnd{ nullptr };
std::atomic<uint64_t>         g_diag_log_until_ms{ 0 };

inline bool IsOtherDevice(device *dev) {
    device *primary_dev = g_primary_device.load(std::memory_order_acquire);
    return primary_dev != nullptr && dev != primary_dev;
}

inline int ResolveEffectiveInputMode(format fmt, int hdr_signal_mode) {
    if (hdr_signal_mode != 0)
        return DetectSwapchainInputMode(color_space::unknown, fmt, hdr_signal_mode);
    color_space cs = static_cast<color_space>(g_gpu.bb_color_space.load(std::memory_order_acquire));
    if (cs == color_space::unknown) {
        const auto out_cs = static_cast<color_space>(g_gpu.dxgi_output_cs_fallback.load(std::memory_order_acquire));
        const format nf = NormalizeColorViewFormat(fmt);
        if (out_cs == color_space::srgb) {
            cs = color_space::srgb;
        } else if (out_cs == color_space::hdr10_pq) {
            cs = (nf == format::r16g16b16a16_float) ? color_space::scrgb : color_space::hdr10_pq;
        } else if (out_cs == color_space::scrgb) {
            cs = color_space::scrgb;
        }
    }
    return DetectSwapchainInputMode(cs, fmt, 0);
}

uint64_t GetQueueNativeKey(command_queue *queue) {
    if (!queue) return 0;
    const uint64_t nat = queue->get_native();
    return nat != 0 ? nat : reinterpret_cast<uint64_t>(queue);
}

QueueFenceState *FindQueueFenceByTokenLocked(uint64_t token) {
    if (token == 0) return nullptr;
    for (auto &kv : g_gpu.queue_fences) {
        if (kv.second.token == token)
            return &kv.second;
    }
    return nullptr;
}

QueueFenceState *GetOrCreateQueueFenceLocked(device *dev, command_queue *queue) {
    if (!dev || !queue) return nullptr;
    if (g_gpu.dev != nullptr && g_gpu.dev != dev) return nullptr;
    if (queue->get_device() != dev) return nullptr;
    const uint64_t key = GetQueueNativeKey(queue);
    if (key == 0) return nullptr;

    auto it = g_gpu.queue_fences.find(key);
    if (it != g_gpu.queue_fences.end()) {
        it->second.api_queue = queue;
        if (!it->second.dev) it->second.dev = dev;
        g_gpu.AddKnownExecQueueKey(key);
        return &it->second;
    }

    ScopedAddonDispatch guard;
    fence new_fence{ 0 };
    if (!dev->create_fence(0, fence_flags::none, &new_fence) || !new_fence.handle)
        return nullptr;

    QueueFenceState qf{};
    qf.dev        = dev;
    qf.api_queue  = queue;
    qf.native_key = key;
    qf.token      = g_gpu.next_queue_token++;
    if (qf.token == 0) qf.token = g_gpu.next_queue_token++;
    qf.f          = new_fence;
    qf.next_val   = 0;
    qf.ts_freq    = 0;
    auto [ins_it, ok] = g_gpu.queue_fences.emplace(key, qf);
    (void)ok;
    g_gpu.AddKnownExecQueueKey(key);
    return &ins_it->second;
}

bool SignalQueueFenceNativeLocked(device *dev, QueueFenceState &qf, bool allow_api_flush) {
    if (!dev || !qf.api_queue || !qf.f.handle) return false;
    if (qf.dev && qf.dev != dev) return false;
    const uint64_t val = qf.next_val + 1ull;
    if (!allow_api_flush && IsD3D12Device(dev)) {
        // Per D3D12 spec, ID3D12CommandQueue::Signal is free-threaded.
        // ReShade 6.8.0's command_queue_impl::signal() calls flush_immediate_command_list()
        // without D3D12CommandQueue::_mutex, which races with ExecuteCommandLists() when
        // signaling a foreign queue (e.g. Q_game from the Present thread).
        const uint64_t nat = qf.api_queue->get_native();
        if (nat != 0) {
            auto *raw_q = reinterpret_cast<ID3D12CommandQueue *>(nat);
            auto *raw_f = reinterpret_cast<ID3D12Fence *>(qf.f.handle);
            if (raw_q && raw_f && SUCCEEDED(raw_q->Signal(raw_f, val))) {
                qf.next_val = val;
                return true;
            }
            return false;
        }
    }
    if (!qf.api_queue->signal(qf.f, val))
        return false;
    qf.next_val = val;
    return true;
}

bool SignalQueueFenceLocked(device *dev, command_queue *queue, uint64_t &out_token, uint64_t &out_val,
                            bool allow_api_flush = true) {
    out_token = 0;
    out_val = 0;
    QueueFenceState *qf = GetOrCreateQueueFenceLocked(dev, queue);
    if (!qf || !qf->f.handle) return false;
    if (!SignalQueueFenceNativeLocked(dev, *qf, allow_api_flush))
        return false;
    out_token = qf->token;
    out_val = qf->next_val;
    return true;
}

bool IsQueueFenceCompletedLocked(device *dev, uint64_t token, uint64_t val) {
    if (token == 0 || val == 0) return true;
    QueueFenceState *qf = FindQueueFenceByTokenLocked(token);
    if (!qf || !qf->f.handle) return true; // Owning queue was already drained and removed
    device *fdev = dev ? dev : qf->dev;
    if (!fdev) return true;
    return fdev->get_completed_fence_value(qf->f) >= val;
}

void DrainAllQueueFencesLocked(device *dev, bool signal_live_queues) {
    if (!dev) return;
    ScopedAddonDispatch guard;
    for (auto &kv : g_gpu.queue_fences) {
        QueueFenceState &qf = kv.second;
        if (!qf.f.handle) continue;
        device *fdev = qf.dev ? qf.dev : dev;
        if (fdev != dev) continue;
        uint64_t wait_val = qf.next_val;
        if (signal_live_queues && qf.api_queue && qf.api_queue->get_device() == dev) {
            if (SignalQueueFenceNativeLocked(dev, qf, /*allow_api_flush=*/false))
                wait_val = qf.next_val;
        }
        if (wait_val > 0 && dev->get_completed_fence_value(qf.f) < wait_val)
            dev->wait(qf.f, wait_val, 500000000ull);
    }
}

void DestroyQueueFencesLocked(device *dev) {
    if (!dev) return;
    DrainAllQueueFencesLocked(dev, true);
    ScopedAddonDispatch guard;
    for (auto it = g_gpu.queue_fences.begin(); it != g_gpu.queue_fences.end();) {
        if (!it->second.dev || it->second.dev == dev) {
            const uint64_t tok = it->second.token;
            if (g_gpu.last_writer_queue_token == tok) {
                g_gpu.last_writer_queue_token = 0;
                g_gpu.last_writer_fence_val = 0;
                g_gpu.writer_queue_needs_post_signal = false;
            }
            if (g_gpu.last_present_queue_token == tok)
                g_gpu.last_present_queue_token = 0;
            if (g_gpu.last_worker_queue_token == tok)
                g_gpu.last_worker_queue_token = 0;
            for (int s = 0; s < 2; ++s) {
                if (g_gpu.io.slot_fence_token[s] == tok) {
                    g_gpu.io.slot_fence_token[s] = 0;
                    g_gpu.io.slot_fence_val[s] = 0;
                    g_gpu.io.slot_needs_post_signal[s] = false;
                }
                if (g_gpu.io.slot_reader_token[s] == tok) {
                    g_gpu.io.slot_reader_token[s] = 0;
                    g_gpu.io.slot_reader_val[s] = 0;
                }
            }
            for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
                if (g_gpu.ts_fence_token[s] == tok) {
                    g_gpu.ts_in_flight[s] = false;
                    g_gpu.ts_fence_token[s] = 0;
                    g_gpu.ts_fence_val[s] = 0;
                    g_gpu.ts_needs_post_signal[s] = false;
                }
            }
            if (it->second.f.handle)
                dev->destroy_fence(it->second.f);
            g_gpu.ClearKnownExecQueueKey(it->second.native_key);
            it = g_gpu.queue_fences.erase(it);
        } else {
            ++it;
        }
    }
    if (g_gpu.queue_fences.empty())
        g_gpu.ClearAllKnownExecQueueKeys();
    bool still_pending =
        g_gpu.writer_queue_needs_post_signal ||
        (g_gpu.io.slot_valid[0] && g_gpu.io.slot_needs_post_signal[0]) ||
        (g_gpu.io.slot_valid[1] && g_gpu.io.slot_needs_post_signal[1]);
    if (!still_pending) {
        for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
            if (g_gpu.ts_in_flight[s] && g_gpu.ts_needs_post_signal[s]) {
                still_pending = true;
                break;
            }
        }
    }
    g_gpu.any_post_submit_pending.store(still_pending, std::memory_order_release);
}

void UpdateAnyPostSubmitPendingLocked() {
    bool pending =
        g_gpu.writer_queue_needs_post_signal ||
        (g_gpu.io.slot_valid[0] && g_gpu.io.slot_needs_post_signal[0]) ||
        (g_gpu.io.slot_valid[1] && g_gpu.io.slot_needs_post_signal[1]);
    if (!pending) {
        for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
            if (g_gpu.ts_in_flight[s] && g_gpu.ts_needs_post_signal[s]) {
                pending = true;
                break;
            }
        }
    }
    g_gpu.any_post_submit_pending.store(pending, std::memory_order_release);
}

// ReShade 6.8.0 fires execute_command_list pre-submit; attach a non-blocking native
// ID3D12CommandQueue::Signal after submission on the next batch's CL or Present without ever
// calling ID3D12CommandQueue::Wait() across Streamline/FG queues (prevents AB-BA deadlocks).
void StampPendingPostSubmitFencesLocked(device *dev, uint64_t only_queue_token = 0) {
    if (!dev || !IsD3D12Device(dev))
        return;

    auto apply_stamped_token = [&](uint64_t tok, uint64_t new_val) {
        if (g_gpu.writer_queue_needs_post_signal && g_gpu.last_writer_queue_token == tok) {
            g_gpu.last_writer_fence_val = new_val;
            g_gpu.writer_queue_needs_post_signal = false;
        }
        for (int s = 0; s < 2; ++s) {
            if (g_gpu.io.slot_valid[s] && g_gpu.io.slot_needs_post_signal[s] &&
                g_gpu.io.slot_fence_token[s] == tok) {
                g_gpu.io.slot_fence_val[s] = new_val;
                g_gpu.io.slot_needs_post_signal[s] = false;
            }
        }
        for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
            if (g_gpu.ts_in_flight[s] && g_gpu.ts_needs_post_signal[s] &&
                g_gpu.ts_fence_token[s] == tok) {
                g_gpu.ts_fence_val[s] = new_val;
                g_gpu.ts_needs_post_signal[s] = false;
            }
        }
    };

    auto try_stamp_token = [&](uint64_t tok) {
        if (tok == 0 || (only_queue_token != 0 && tok != only_queue_token))
            return;
        QueueFenceState *qf = FindQueueFenceByTokenLocked(tok);
        if (!qf || !qf->f.handle) {
            if (g_gpu.last_writer_queue_token == tok) {
                g_gpu.last_writer_queue_token = 0;
                g_gpu.last_writer_fence_val = 0;
                g_gpu.writer_queue_needs_post_signal = false;
            }
            for (int s = 0; s < 2; ++s) {
                if (g_gpu.io.slot_fence_token[s] == tok)
                    g_gpu.io.slot_needs_post_signal[s] = false;
            }
            for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
                if (g_gpu.ts_fence_token[s] == tok)
                    g_gpu.ts_needs_post_signal[s] = false;
            }
            return;
        }
        if (qf->api_queue && qf->api_queue->get_device() == dev &&
            SignalQueueFenceNativeLocked(dev, *qf, /*allow_api_flush=*/false)) {
            apply_stamped_token(tok, qf->next_val);
        }
    };

    if (g_gpu.writer_queue_needs_post_signal)
        try_stamp_token(g_gpu.last_writer_queue_token);
    for (int s = 0; s < 2; ++s) {
        if (g_gpu.io.slot_valid[s] && g_gpu.io.slot_needs_post_signal[s])
            try_stamp_token(g_gpu.io.slot_fence_token[s]);
    }
    for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
        if (g_gpu.ts_in_flight[s] && g_gpu.ts_needs_post_signal[s])
            try_stamp_token(g_gpu.ts_fence_token[s]);
    }
    UpdateAnyPostSubmitPendingLocked();
}

bool IsForeignWriterIdleForImmediateLocked(device *dev, command_queue *target_q) {
    if (!dev || !target_q || !IsD3D12Device(dev))
        return true;
    if (g_gpu.last_writer_queue_token == 0 || g_gpu.last_writer_fence_val == 0)
        return true;
    QueueFenceState *target_qf = GetOrCreateQueueFenceLocked(dev, target_q);
    if (!target_qf || target_qf->token == g_gpu.last_writer_queue_token)
        return true;
    QueueFenceState *writer_qf = FindQueueFenceByTokenLocked(g_gpu.last_writer_queue_token);
    if (!writer_qf || !writer_qf->f.handle) {
        g_gpu.last_writer_queue_token = 0;
        g_gpu.last_writer_fence_val = 0;
        g_gpu.writer_queue_needs_post_signal = false;
        UpdateAnyPostSubmitPendingLocked();
        return true;
    }
    if (g_gpu.writer_queue_needs_post_signal) {
        StampPendingPostSubmitFencesLocked(dev, writer_qf->token);
        if (g_gpu.writer_queue_needs_post_signal)
            return false;
    }
    if (dev->get_completed_fence_value(writer_qf->f) < g_gpu.last_writer_fence_val)
        return false;
    g_gpu.last_writer_queue_token = 0;
    g_gpu.last_writer_fence_val = 0;
    g_gpu.writer_queue_needs_post_signal = false;
    UpdateAnyPostSubmitPendingLocked();
    return true;
}

bool IsForeignWriterIdleForWorkerLocked(device *dev) {
    if (!dev || !IsD3D12Device(dev))
        return true;
    if (g_gpu.last_writer_queue_token == 0 || g_gpu.last_writer_fence_val == 0)
        return true;
    if (g_gpu.last_worker_queue_token != 0) {
        if (g_gpu.last_writer_queue_token == g_gpu.last_worker_queue_token)
            return true;
    } else if (g_gpu.last_present_queue_token == 0 ||
               g_gpu.last_writer_queue_token != g_gpu.last_present_queue_token) {
        return true;
    }
    QueueFenceState *writer_qf = FindQueueFenceByTokenLocked(g_gpu.last_writer_queue_token);
    if (!writer_qf || !writer_qf->f.handle) {
        g_gpu.last_writer_queue_token = 0;
        g_gpu.last_writer_fence_val = 0;
        g_gpu.writer_queue_needs_post_signal = false;
        UpdateAnyPostSubmitPendingLocked();
        return true;
    }
    if (g_gpu.writer_queue_needs_post_signal) {
        StampPendingPostSubmitFencesLocked(dev, writer_qf->token);
        if (g_gpu.writer_queue_needs_post_signal)
            return false;
    }
    if (dev->get_completed_fence_value(writer_qf->f) < g_gpu.last_writer_fence_val)
        return false;
    g_gpu.last_writer_queue_token = 0;
    g_gpu.last_writer_fence_val = 0;
    g_gpu.writer_queue_needs_post_signal = false;
    UpdateAnyPostSubmitPendingLocked();
    return true;
}

uint64_t GetSteadyNowMs() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_gpu.start_time).count();
    return static_cast<uint64_t>(ms < 0 ? 0 : ms) + 1ull;
}

bool IsDiagLogActive() {
    const uint64_t until_ms = g_diag_log_until_ms.load(std::memory_order_relaxed);
    if (until_ms == 0) return false;
    if (GetSteadyNowMs() <= until_ms) return true;
    g_diag_log_until_ms.store(0, std::memory_order_relaxed);
    return false;
}

void RetireTexLocked(device *dev, Tex2D &t, bool defer_d3d12 = true) {
    if (!t.res.handle && !t.srv.handle && !t.uav.handle) {
        t.width = 0;
        t.height = 0;
        t.fmt = format::unknown;
        return;
    }
    if (defer_d3d12 && IsD3D12Device(dev)) {
        RetiredGpuObject obj{};
        obj.res = t.res;
        obj.srv = t.srv;
        obj.uav = t.uav;
        obj.grace_native_eofs_left = 2;
        obj.retire_tp = std::chrono::steady_clock::now();
        obj.fences_stamped = false;
        g_gpu.retired_queue.push_back(std::move(obj));
        t.res = { 0 };
        t.srv = { 0 };
        t.uav = { 0 };
        t.width = 0;
        t.height = 0;
        t.fmt = format::unknown;
        return;
    }
    DestroyTex(dev, t);
}

void RetireResourceViewLocked(device *dev, resource_view &v, bool defer_d3d12 = true) {
    if (!v.handle) return;
    if (defer_d3d12 && IsD3D12Device(dev)) {
        RetiredGpuObject obj{};
        obj.srv = v;
        obj.grace_native_eofs_left = 2;
        obj.retire_tp = std::chrono::steady_clock::now();
        obj.fences_stamped = false;
        g_gpu.retired_queue.push_back(std::move(obj));
        v = { 0 };
        return;
    }
    if (dev) {
        ScopedAddonDispatch guard;
        dev->destroy_resource_view(v);
    }
    v = { 0 };
}

void FlushAllRetiredGpuObjectsLocked(device *dev) {
    if (g_gpu.retired_queue.empty()) return;
    if (IsD3D12Device(dev))
        DrainAllQueueFencesLocked(dev, true);
    ScopedAddonDispatch guard;
    if (dev) {
        for (auto &r : g_gpu.retired_queue) {
            if (r.srv.handle) dev->destroy_resource_view(r.srv);
            if (r.uav.handle) dev->destroy_resource_view(r.uav);
            if (r.res.handle) dev->destroy_resource(r.res);
        }
    }
    g_gpu.retired_queue.clear();
    g_gpu.presents_since_retire_eof = 0;
}

void ReapRetiredGpuObjectsOnPresentLocked(command_queue *present_queue, device *dev, bool native_eof_tick) {
    if (present_queue && IsD3D12Device(dev))
        GetOrCreateQueueFenceLocked(dev, present_queue);

    if (g_gpu.retired_queue.empty()) {
        g_gpu.presents_since_retire_eof = 0;
        return;
    }
    if (!dev) {
        g_gpu.retired_queue.clear();
        g_gpu.presents_since_retire_eof = 0;
        return;
    }
    if (!IsD3D12Device(dev)) {
        FlushAllRetiredGpuObjectsLocked(dev);
        return;
    }
    if (!present_queue)
        return;

    // Advance retirement grace strictly on native EOFs (ignoring 3x/4x MFG generated Presents),
    // with a 16-Present safety backstop so static/paused swapchains still reap cleanly.
    bool advance_grace = native_eof_tick;
    if (native_eof_tick) {
        g_gpu.presents_since_retire_eof = 0;
    } else {
        if (g_gpu.presents_since_retire_eof < 64)
            g_gpu.presents_since_retire_eof++;
        if (g_gpu.presents_since_retire_eof >= 16) {
            advance_grace = true;
            g_gpu.presents_since_retire_eof = 0;
        }
    }

    // Require BOTH >= 2 native EOFs AND >= 250ms wall-clock grace before stamping fences so
    // generated 2x-6x FG Presents can never drain grace before parallel worker-thread command
    // lists finish submitting to Q_game.
    constexpr auto kMinRetireWallClockGrace = std::chrono::milliseconds(250);
    const auto now_tp = std::chrono::steady_clock::now();

    bool need_stamp = false;
    for (auto &r : g_gpu.retired_queue) {
        if (r.grace_native_eofs_left > 0) {
            if (advance_grace)
                --r.grace_native_eofs_left;
        }
        if (r.grace_native_eofs_left <= 0 && !r.fences_stamped &&
            (now_tp - r.retire_tp) >= kMinRetireWallClockGrace) {
            need_stamp = true;
        }
    }

    if (need_stamp) {
        std::vector<RetiredFenceReq> snapshot;
        snapshot.reserve(g_gpu.queue_fences.size());
        for (auto &kv : g_gpu.queue_fences) {
            QueueFenceState &qf = kv.second;
            if (!qf.api_queue || !qf.f.handle || (qf.dev && qf.dev != dev))
                continue;
            const bool is_present_q = (qf.api_queue == present_queue);
            if (SignalQueueFenceNativeLocked(dev, qf, /*allow_api_flush=*/is_present_q)) {
                snapshot.push_back(RetiredFenceReq{ qf.token, qf.next_val });
            } else if (qf.next_val > 0) {
                snapshot.push_back(RetiredFenceReq{ qf.token, qf.next_val });
            }
        }
        if (!snapshot.empty()) {
            for (auto &r : g_gpu.retired_queue) {
                if (r.grace_native_eofs_left <= 0 && !r.fences_stamped &&
                    (now_tp - r.retire_tp) >= kMinRetireWallClockGrace) {
                    r.wait_fences = snapshot;
                    r.fences_stamped = true;
                }
            }
        }
    }

    ScopedAddonDispatch guard;
    size_t write_idx = 0;
    for (size_t i = 0; i < g_gpu.retired_queue.size(); ++i) {
        RetiredGpuObject &r = g_gpu.retired_queue[i];
        bool all_fences_cleared = (r.grace_native_eofs_left <= 0 && r.fences_stamped);
        if (all_fences_cleared) {
            for (const auto &req : r.wait_fences) {
                if (!IsQueueFenceCompletedLocked(dev, req.queue_token, req.target_val)) {
                    all_fences_cleared = false;
                    break;
                }
            }
        }
        if (all_fences_cleared) {
            if (r.srv.handle) dev->destroy_resource_view(r.srv);
            if (r.uav.handle) dev->destroy_resource_view(r.uav);
            if (r.res.handle) dev->destroy_resource(r.res);
        } else {
            if (write_idx != i)
                g_gpu.retired_queue[write_idx] = std::move(r);
            ++write_idx;
        }
    }
    g_gpu.retired_queue.resize(write_idx);
}

bool IsOwnInternalTextureHandleLocked(uint64_t h) {
    if (h == 0) return false;
    if (h == g_gpu.io.src[0].res.handle ||
        h == g_gpu.io.src[1].res.handle ||
        h == g_gpu.io.out_boost.res.handle ||
        h == g_gpu.io.shot_backup.res.handle ||
        h == g_gpu.io.inv_src.res.handle ||
        h == g_gpu.io.inv_out.res.handle ||
        h == g_gpu.ts_readback.handle)
        return true;
    if (h == g_gpu.tex_row_hist_count.res.handle ||
        h == g_gpu.tex_row_hist_offset10.res.handle ||
        h == g_gpu.tex_row_hist_max_nits.res.handle ||
        h == g_gpu.tex_row_meta.res.handle ||
        h == g_gpu.tex_hlpq_a.res.handle ||
        h == g_gpu.tex_hlpq_b.res.handle)
        return true;
    if (h == g_gpu.tex_apl.res.handle ||
        h == g_gpu.tex_boost_params.res.handle ||
        h == g_gpu.tex_apl_instant.res.handle ||
        h == g_gpu.tex_apl_prev.res.handle ||
        h == g_gpu.tex_fast_pq_nits.res.handle ||
        h == g_gpu.tex_pq_frame_nits.res.handle ||
        h == g_gpu.tex_pq_frame_boost.res.handle ||
        h == g_gpu.tex_apl_clock.res.handle ||
        h == g_gpu.tex_neural_prev.res.handle ||
        h == g_gpu.tex_neural_clock.res.handle ||
        h == g_gpu.tex_neural_state.res.handle)
        return true;
    for (const auto &r : g_gpu.retired_queue) {
        if (r.res.handle == h)
            return true;
    }
    return false;
}

void DestroyTargetSrvCacheLocked(device *dev, bool defer_d3d12 = true) {
    if (dev) {
        for (auto &kv : g_gpu.target_srv_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, defer_d3d12);
        }
        for (auto &kv : g_gpu.target_uav_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, defer_d3d12);
        }
    }
    g_gpu.target_srv_cache.clear();
    g_gpu.target_uav_cache.clear();
    g_gpu.RefreshTargetCacheFastLocked();
}

resource_view GetOrCreateTargetUavLocked(device *dev, resource target_res, const resource_desc &tdesc, bool is_swapchain_bb) {
    if (!target_res.handle || !IsD3D12Device(dev) || !g_gpu.d3d12_typed_uav_load)
        return { 0 };
    if (is_swapchain_bb && !g_gpu.bb_supports_uav.load(std::memory_order_acquire))
        return { 0 };
    if ((tdesc.usage & resource_usage::unordered_access) == resource_usage::undefined)
        return { 0 };
    const format nf = NormalizeColorViewFormat(tdesc.texture.format);
    if (nf != format::r10g10b10a2_unorm && nf != format::r16g16b16a16_float)
        return { 0 };
    auto it = g_gpu.target_uav_cache.find(target_res.handle);
    if (it != g_gpu.target_uav_cache.end())
        return it->second;
    if (g_gpu.target_uav_cache.size() >= 32) {
        for (auto &kv : g_gpu.target_uav_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, true);
        }
        g_gpu.target_uav_cache.clear();
        g_gpu.RefreshTargetCacheFastLocked();
    }
    resource_view uav{ 0 };
    if (!dev->create_resource_view(target_res, resource_usage::unordered_access, resource_view_desc(nf), &uav))
        return { 0 };
    g_gpu.target_uav_cache[target_res.handle] = uav;
    g_gpu.RefreshTargetCacheFastLocked();
    return uav;
}

resource_view GetOrCreateTargetSrvLocked(device *dev, resource target_res, const resource_desc &tdesc, bool is_swapchain_bb) {
    if (!dev || !target_res.handle) return { 0 };
    if (is_swapchain_bb && !g_gpu.bb_supports_srv.load(std::memory_order_acquire))
        return { 0 };
    if ((tdesc.usage & resource_usage::shader_resource) == resource_usage::undefined)
        return { 0 };
    if (!IsD3D12Device(dev)) {
        auto *tex11 = reinterpret_cast<ID3D11Texture2D *>(target_res.handle);
        D3D11_TEXTURE2D_DESC d11 = {};
        if (tex11) tex11->GetDesc(&d11);
        if ((d11.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
            return { 0 };
    }
    auto it = g_gpu.target_srv_cache.find(target_res.handle);
    if (it != g_gpu.target_srv_cache.end())
        return it->second;
    if (g_gpu.target_srv_cache.size() >= 32) {
        for (auto &kv : g_gpu.target_srv_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, true);
        }
        g_gpu.target_srv_cache.clear();
        g_gpu.RefreshTargetCacheFastLocked();
    }
    const format nf = NormalizeColorViewFormat(tdesc.texture.format);
    resource_view srv{ 0 };
    if (!dev->create_resource_view(target_res, resource_usage::shader_resource, resource_view_desc(nf), &srv))
        return { 0 };
    g_gpu.target_srv_cache[target_res.handle] = srv;
    g_gpu.RefreshTargetCacheFastLocked();
    return srv;
}

void DestroyStage(device *dev, StageGpu &st) {
    if (!dev) return;
    if (st.pipe.handle) { dev->destroy_pipeline(st.pipe); st.pipe = { 0 }; }
    if (st.layout.handle) { dev->destroy_pipeline_layout(st.layout); st.layout = { 0 }; }
}

bool CreateStage(device *dev, uint32_t srv_count, uint32_t uav_count, const fo32_shaders::ShaderBlob &blob,
                 bool is_d3d12, const char *name, StageGpu &out_st) {
    DestroyStage(dev, out_st);

    constant_range c_range = {};
    c_range.binding = 0;
    c_range.dx_register_index = 0;
    c_range.dx_register_space = 0;
    c_range.count = static_cast<uint32_t>(sizeof(AddonCB) / sizeof(uint32_t));
    c_range.visibility = shader_stage::compute;

    descriptor_range srv_range = {};
    srv_range.binding = 0;
    srv_range.dx_register_index = 0;
    srv_range.dx_register_space = 0;
    srv_range.count = srv_count;
    srv_range.array_size = 1;
    srv_range.type = descriptor_type::texture_shader_resource_view;
    srv_range.visibility = shader_stage::compute;

    descriptor_range uav_range = {};
    uav_range.binding = 0;
    uav_range.dx_register_index = 0;
    uav_range.dx_register_space = 0;
    uav_range.count = uav_count;
    uav_range.array_size = 1;
    uav_range.type = descriptor_type::texture_unordered_access_view;
    uav_range.visibility = shader_stage::compute;

    descriptor_range smp_range = {};
    smp_range.binding = 0;
    smp_range.dx_register_index = 0;
    smp_range.dx_register_space = 0;
    smp_range.count = 2;
    smp_range.array_size = 1;
    smp_range.type = descriptor_type::sampler;
    smp_range.visibility = shader_stage::compute;

    pipeline_layout_param params[4] = {
        pipeline_layout_param(c_range),
        pipeline_layout_param(srv_range),
        pipeline_layout_param(uav_range),
        pipeline_layout_param(smp_range),
    };

    if (!dev->create_pipeline_layout(4, params, &out_st.layout)) {
        reshade::log::message(reshade::log::level::error,
            (std::string("FO32U2P_EOTF_PreFG: create_pipeline_layout failed for ") + name).c_str());
        return false;
    }

    shader_desc cs_desc = {};
    cs_desc.code = is_d3d12 ? blob.dxil : blob.dxbc;
    cs_desc.code_size = is_d3d12 ? blob.dxil_size : blob.dxbc_size;

    pipeline_subobject subobj = {};
    subobj.type = pipeline_subobject_type::compute_shader;
    subobj.count = 1;
    subobj.data = &cs_desc;

    if (!dev->create_pipeline(out_st.layout, 1, &subobj, &out_st.pipe)) {
        reshade::log::message(reshade::log::level::error,
            (std::string("FO32U2P_EOTF_PreFG: create_pipeline failed for ") + name).c_str());
        DestroyStage(dev, out_st);
        return false;
    }
    return true;
}

void CreateStageVariantPipe(device *dev, pipeline_layout layout, const fo32_shaders::ShaderBlob &blob, pipeline &out_pipe) {
    if (out_pipe.handle && dev) {
        dev->destroy_pipeline(out_pipe);
        out_pipe = { 0 };
    }
    if (!dev || !layout.handle || !blob.dxil || blob.dxil_size == 0)
        return;
    shader_desc cs_desc = {};
    cs_desc.code = blob.dxil;
    cs_desc.code_size = blob.dxil_size;
    pipeline_subobject subobj = {};
    subobj.type = pipeline_subobject_type::compute_shader;
    subobj.count = 1;
    subobj.data = &cs_desc;
    if (!dev->create_pipeline(layout, 1, &subobj, &out_pipe))
        out_pipe = { 0 };
}

void DestroyResolutionTexturesLocked(device *dev, bool defer_d3d12 = true) {
    DestroyTargetSrvCacheLocked(dev, defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.src[0], defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.src[1], defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.out_boost, defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.shot_backup, defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.inv_src, defer_d3d12);
    RetireTexLocked(dev, g_gpu.io.inv_out, defer_d3d12);
    g_gpu.io.width = 0;
    g_gpu.io.height = 0;
    g_gpu.io.fmt = format::unknown;
    g_gpu.io.last_captured_slot = -1;
    g_gpu.io.next_capture_slot = 0;
    g_gpu.io.slot_fence_token[0] = 0;
    g_gpu.io.slot_fence_token[1] = 0;
    g_gpu.io.slot_fence_val[0] = 0;
    g_gpu.io.slot_fence_val[1] = 0;
    g_gpu.io.slot_needs_post_signal[0] = false;
    g_gpu.io.slot_needs_post_signal[1] = false;
    g_gpu.io.slot_reader_token[0] = 0;
    g_gpu.io.slot_reader_token[1] = 0;
    g_gpu.io.slot_reader_val[0] = 0;
    g_gpu.io.slot_reader_val[1] = 0;
    g_gpu.io.slot_valid[0] = false;
    g_gpu.io.slot_valid[1] = false;
    UpdateAnyPostSubmitPendingLocked();

    RetireTexLocked(dev, g_gpu.tex_row_hist_count, defer_d3d12);
    RetireTexLocked(dev, g_gpu.tex_row_hist_offset10, defer_d3d12);
    RetireTexLocked(dev, g_gpu.tex_row_hist_max_nits, defer_d3d12);
    RetireTexLocked(dev, g_gpu.tex_row_meta, defer_d3d12);
    RetireTexLocked(dev, g_gpu.tex_hlpq_a, defer_d3d12);
    RetireTexLocked(dev, g_gpu.tex_hlpq_b, defer_d3d12);
    g_gpu.res_w = 0;
    g_gpu.res_h = 0;
    g_gpu.idle_timer_armed = false;
    g_gpu.shot_buf_idle_timer_armed = false;
}

void DestroyPersistentTexturesLocked(device *dev) {
    DestroyTex(dev, g_gpu.tex_apl);
    DestroyTex(dev, g_gpu.tex_boost_params);
    DestroyTex(dev, g_gpu.tex_apl_instant);
    DestroyTex(dev, g_gpu.tex_apl_prev);
    DestroyTex(dev, g_gpu.tex_fast_pq_nits);
    DestroyTex(dev, g_gpu.tex_pq_frame_nits);
    DestroyTex(dev, g_gpu.tex_pq_frame_boost);
    DestroyTex(dev, g_gpu.tex_apl_clock);
    DestroyTex(dev, g_gpu.tex_neural_prev);
    DestroyTex(dev, g_gpu.tex_neural_clock);
    DestroyTex(dev, g_gpu.tex_neural_state);
    g_gpu.persistent_ready = false;
    g_gpu.last_applied_eotf_settings_gen = 0;
}

void DestroyAllGpuLocked(device *dev) {
    if (!dev) return;
    ScopedAddonDispatch guard;

    // Drain GPU work across all tracked queues BEFORE destroying active, persistent, or retired resources.
    if (command_queue *q = g_queue.load(std::memory_order_acquire)) {
        if (q->get_device() == dev) {
            q->wait_idle();
            g_queue.compare_exchange_strong(q, nullptr, std::memory_order_acq_rel);
        }
    }
    DrainAllQueueFencesLocked(dev, true);

    FlushAllRetiredGpuObjectsLocked(dev);
    DestroyResolutionTexturesLocked(dev, false);
    DestroyPersistentTexturesLocked(dev);

    if (g_gpu.ts_readback.handle) { dev->destroy_resource(g_gpu.ts_readback); g_gpu.ts_readback = { 0 }; }
    if (g_gpu.ts_heap.handle) { dev->destroy_query_heap(g_gpu.ts_heap); g_gpu.ts_heap = { 0 }; }
    std::memset(g_gpu.ts_fence_token, 0, sizeof(g_gpu.ts_fence_token));
    std::memset(g_gpu.ts_fence_val, 0, sizeof(g_gpu.ts_fence_val));
    std::memset(g_gpu.ts_in_flight, 0, sizeof(g_gpu.ts_in_flight));
    std::memset(g_gpu.ts_needs_post_signal, 0, sizeof(g_gpu.ts_needs_post_signal));
    g_gpu.ts_next_slot = 0;
    g_gpu.last_imm_src_slot = -1;
    g_gpu.last_imm_ts_slot = -1;
    g_gpu.last_imm_gpu_write = false;
    g_gpu.pending_post_signal_arm_seq = 0;
    g_gpu.last_applied_eotf_settings_gen = 0;
    g_gpu.last_dxgi_output_probe_ms = 0;

    DestroyQueueFencesLocked(dev);
    g_gpu.bb_supports_srv.store(false, std::memory_order_release);
    g_gpu.bb_supports_uav.store(false, std::memory_order_release);
    g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(color_space::unknown), std::memory_order_release);
    g_gpu.last_effective_mode.store(3, std::memory_order_release);
    g_gpu.running_prefg.store(false, std::memory_order_release);
    g_gpu.d3d12_typed_uav_load = false;
    g_gpu.status_note = "Waiting for swapchain...";
    g_gpu.boost_count_win.store(0, std::memory_order_release);
    g_gpu.present_count_win.store(0, std::memory_order_release);
    g_gpu.ui_boosts_per_sec.store(0.0f, std::memory_order_release);
    g_gpu.ui_presents_per_sec.store(0.0f, std::memory_order_release);
    g_gpu.ui_gpu_pass_ms.store(-1.0f, std::memory_order_release);
    g_gpu.rate_window_start_ms = 0;

    auto kill_pipe = [&](pipeline &p) { if (p.handle) { dev->destroy_pipeline(p); p = { 0 }; } };
    kill_pipe(g_gpu.pipe_hl_h_pq);
    kill_pipe(g_gpu.pipe_hl_h_scrgb);
    kill_pipe(g_gpu.pipe_main_pq_clean);
    kill_pipe(g_gpu.pipe_main_scrgb_clean);
    kill_pipe(g_gpu.pipe_main_ip_pq_fast);
    kill_pipe(g_gpu.pipe_main_ip_pq_full);
    kill_pipe(g_gpu.pipe_main_ip_scrgb_fast);
    kill_pipe(g_gpu.pipe_main_ip_scrgb_full);

    DestroyStage(dev, g_gpu.st_setup);
    DestroyStage(dev, g_gpu.st_build);
    DestroyStage(dev, g_gpu.st_solve);
    DestroyStage(dev, g_gpu.st_hl_h);
    DestroyStage(dev, g_gpu.st_hl_v);
    DestroyStage(dev, g_gpu.st_main);
    DestroyStage(dev, g_gpu.st_main_inplace);
    DestroyStage(dev, g_gpu.st_inv_shot);

    if (g_gpu.smp_point.handle)  { dev->destroy_sampler(g_gpu.smp_point);  g_gpu.smp_point = { 0 }; }
    if (g_gpu.smp_linear.handle) { dev->destroy_sampler(g_gpu.smp_linear); g_gpu.smp_linear = { 0 }; }

    g_gpu.initialized = false;
    g_gpu.init_failed = false;
    g_gpu.is_d3d12 = false;
    g_gpu.dev = nullptr;
}

bool EnsurePipelinesLocked(device *dev) {
    if (g_gpu.initialized && g_gpu.dev == dev) return true;
    if (g_gpu.init_failed && g_gpu.dev == dev) return false;
    if (g_gpu.dev && g_gpu.dev != dev)
        DestroyAllGpuLocked(g_gpu.dev);

    const device_api api = dev->get_api();
    if (api != device_api::d3d12 && api != device_api::d3d11) {
        g_gpu.init_failed = true;
        g_gpu.dev = dev;
        g_gpu.status_note = "Unsupported graphics API (requires DX11 or DX12)";
        return false;
    }

    const bool is_d3d12 = (api == device_api::d3d12);
    g_gpu.is_d3d12 = is_d3d12;
    g_gpu.d3d12_typed_uav_load = is_d3d12 && CheckD3D12TypedUavLoadSupport(dev);
    g_gpu.dev = dev;

    sampler_desc pt_desc(filter_mode::min_mag_mip_point, texture_address_mode::clamp,
                         texture_address_mode::clamp, texture_address_mode::clamp);
    sampler_desc ln_desc(filter_mode::min_mag_linear_mip_point, texture_address_mode::clamp,
                         texture_address_mode::clamp, texture_address_mode::clamp);
    if (!dev->create_sampler(pt_desc, &g_gpu.smp_point) ||
        !dev->create_sampler(ln_desc, &g_gpu.smp_linear)) {
        DestroyAllGpuLocked(dev);
        g_gpu.init_failed = true;
        g_gpu.dev = dev;
        return false;
    }

    if (!CreateStage(dev, 2, 7, fo32_shaders::kSetupBlob, is_d3d12, "CS_SetupAndClear", g_gpu.st_setup) ||
        !CreateStage(dev, 3, 4, fo32_shaders::kBuildBlob, is_d3d12, "CS_BuildRowHistogram", g_gpu.st_build) ||
        !CreateStage(dev, 8, 8, fo32_shaders::kSolveBlob, is_d3d12, "CS_SolveSmoothAndBuildLUT", g_gpu.st_solve) ||
        !CreateStage(dev, 3, 1, fo32_shaders::kHlHBlob,   is_d3d12, "CS_HL_ExtractAndBilateralH", g_gpu.st_hl_h) ||
        !CreateStage(dev, 2, 1, fo32_shaders::kHlVBlob,     is_d3d12, "CS_HL_BilateralV", g_gpu.st_hl_v) ||
        !CreateStage(dev, 8, 1, fo32_shaders::kMainBlob,    is_d3d12, "CS_MainBoost", g_gpu.st_main) ||
        !CreateStage(dev, 4, 1, fo32_shaders::kInvShotBlob, is_d3d12, "CS_InverseBoostForScreenshot", g_gpu.st_inv_shot)) {
        DestroyAllGpuLocked(dev);
        g_gpu.init_failed = true;
        g_gpu.dev = dev;
        g_gpu.status_note = "Compute shader creation failed";
        return false;
    }

    if (is_d3d12) {
        CreateStageVariantPipe(dev, g_gpu.st_hl_h.layout, fo32_shaders::kHlHPqBlob,          g_gpu.pipe_hl_h_pq);
        CreateStageVariantPipe(dev, g_gpu.st_hl_h.layout, fo32_shaders::kHlHScrgbBlob,       g_gpu.pipe_hl_h_scrgb);
        CreateStageVariantPipe(dev, g_gpu.st_main.layout, fo32_shaders::kMainPqCleanBlob,    g_gpu.pipe_main_pq_clean);
        CreateStageVariantPipe(dev, g_gpu.st_main.layout, fo32_shaders::kMainScrgbCleanBlob, g_gpu.pipe_main_scrgb_clean);
    }

    if (is_d3d12 && g_gpu.d3d12_typed_uav_load) {
        // Optional zero-copy in-place UAV main pass (gracefully falls back to st_main + copy if unavailable)
        if (!CreateStage(dev, 7, 1, fo32_shaders::kMainInPlaceBlob, true, "CS_MainBoostInPlace", g_gpu.st_main_inplace)) {
            g_gpu.d3d12_typed_uav_load = false;
        } else {
            CreateStageVariantPipe(dev, g_gpu.st_main_inplace.layout, fo32_shaders::kMainInPlacePqFastBlob,    g_gpu.pipe_main_ip_pq_fast);
            CreateStageVariantPipe(dev, g_gpu.st_main_inplace.layout, fo32_shaders::kMainInPlacePqFullBlob,    g_gpu.pipe_main_ip_pq_full);
            CreateStageVariantPipe(dev, g_gpu.st_main_inplace.layout, fo32_shaders::kMainInPlaceScrgbFastBlob, g_gpu.pipe_main_ip_scrgb_fast);
            CreateStageVariantPipe(dev, g_gpu.st_main_inplace.layout, fo32_shaders::kMainInPlaceScrgbFullBlob, g_gpu.pipe_main_ip_scrgb_full);
        }
    }

    if (is_d3d12 && dev->check_capability(device_caps::copy_query_heap_results)) {
        query_heap qh{ 0 };
        if (dev->create_query_heap(query_type::timestamp, GpuState::kTsSlots * 2u, &qh)) {
            resource rb{ 0 };
            resource_desc rbd(static_cast<uint64_t>(GpuState::kTsSlots) * 2ull * sizeof(uint64_t),
                              memory_heap::readback, resource_usage::copy_dest);
            if (dev->create_resource(rbd, nullptr, resource_usage::copy_dest, &rb)) {
                g_gpu.ts_heap = qh;
                g_gpu.ts_readback = rb;
                dev->set_resource_name(g_gpu.ts_readback, "FO32_TsReadback");
            } else {
                dev->destroy_query_heap(qh);
            }
        }
    }

    g_gpu.initialized = true;
    g_gpu.init_failed = false;
    return true;
}

bool EnsurePersistentTexturesLocked(device *dev) {
    if (g_gpu.persistent_ready) return true;
    constexpr auto rw_usage = resource_usage::shader_resource | resource_usage::unordered_access;
    constexpr auto init_uav = resource_usage::unordered_access;

    const bool ok =
        CreateTex(dev, 2,    1,  format::r32g32b32a32_float, rw_usage, init_uav, true, true, g_gpu.tex_apl,            "FO32_APL") &&
        CreateTex(dev, 5,    1,  format::r32g32b32a32_float, rw_usage, init_uav, true, true, g_gpu.tex_boost_params,   "FO32_BoostParams") &&
        CreateTex(dev, 1,    1,  format::r32g32b32a32_float, rw_usage, init_uav, true, true, g_gpu.tex_apl_instant,    "FO32_APLInstant") &&
        CreateTex(dev, 2,    1,  format::r32g32b32a32_float, rw_usage, init_uav, true, true, g_gpu.tex_apl_prev,       "FO32_APLPrev") &&
        CreateTex(dev, 129,  1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_fast_pq_nits,   "FO32_FastPQNits") &&
        CreateTex(dev, 1024, 1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_pq_frame_nits,  "FO32_PQFrameNits") &&
        CreateTex(dev, 1024, 1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_pq_frame_boost, "FO32_PQFrameBoost") &&
        CreateTex(dev, 5,    1,  format::r32_sint,           rw_usage, init_uav, true, true, g_gpu.tex_apl_clock,      "FO32_APLClock") &&
        CreateTex(dev, 16,   16, format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_neural_prev,    "FO32_NeuralPrev") &&
        CreateTex(dev, 3,    1,  format::r32_sint,           rw_usage, init_uav, true, true, g_gpu.tex_neural_clock,   "FO32_NeuralClock") &&
        CreateTex(dev, 4,    1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_neural_state,   "FO32_NeuralState");

    if (!ok) {
        DestroyPersistentTexturesLocked(dev);
        return false;
    }
    g_gpu.persistent_ready = true;
    return true;
}

bool EnsureResolutionTexturesLocked(device *dev, uint32_t w, uint32_t h, format fmt) {
    const format norm_fmt = NormalizeColorViewFormat(fmt);
    if (w == 0 || h == 0 || norm_fmt == format::unknown) return false;

    if (g_gpu.res_w != w || g_gpu.res_h != h) {
        RetireTexLocked(dev, g_gpu.tex_row_hist_count, true);
        RetireTexLocked(dev, g_gpu.tex_row_hist_offset10, true);
        RetireTexLocked(dev, g_gpu.tex_row_hist_max_nits, true);
        RetireTexLocked(dev, g_gpu.tex_row_meta, true);
        RetireTexLocked(dev, g_gpu.tex_hlpq_a, true);
        RetireTexLocked(dev, g_gpu.tex_hlpq_b, true);

        const uint32_t tile_y = (h + 31u) / 32u;
        const uint32_t row_tex_h = tile_y * 16u;
        const uint32_t half_w = (w + 1u) / 2u;
        const uint32_t half_h = (h + 1u) / 2u;
        constexpr auto rw_usage = resource_usage::shader_resource | resource_usage::unordered_access;
        constexpr auto init_uav = resource_usage::unordered_access;

        const bool ok =
            CreateTex(dev, 17, row_tex_h, format::r32_sint,  rw_usage, init_uav, true, true, g_gpu.tex_row_hist_count,    "FO32_RowHistCount") &&
            CreateTex(dev, 16, row_tex_h, format::r32_sint,  rw_usage, init_uav, true, true, g_gpu.tex_row_hist_offset10, "FO32_RowHistOffset10") &&
            CreateTex(dev, 16, row_tex_h, format::r32_sint,  rw_usage, init_uav, true, true, g_gpu.tex_row_hist_max_nits, "FO32_RowHistMaxNits") &&
            CreateTex(dev, 1,  tile_y,    format::r32_sint,  rw_usage, init_uav, true, true, g_gpu.tex_row_meta,          "FO32_RowMeta") &&
            CreateTex(dev, half_w, half_h, format::r16_float, rw_usage, init_uav, true, true, g_gpu.tex_hlpq_a,           "FO32_HLPQ_A") &&
            CreateTex(dev, half_w, half_h, format::r16_float, rw_usage, init_uav, true, true, g_gpu.tex_hlpq_b,           "FO32_HLPQ_B");

        if (!ok) {
            DestroyResolutionTexturesLocked(dev, true);
            return false;
        }
        g_gpu.res_w = w;
        g_gpu.res_h = h;
    }

    if (g_gpu.io.width != w || g_gpu.io.height != h || g_gpu.io.fmt != norm_fmt ||
        !g_gpu.io.src[0].valid() || !g_gpu.io.src[1].valid() || !g_gpu.io.out_boost.valid()) {
        DestroyTargetSrvCacheLocked(dev, true);
        RetireTexLocked(dev, g_gpu.io.src[0], true);
        RetireTexLocked(dev, g_gpu.io.src[1], true);
        RetireTexLocked(dev, g_gpu.io.out_boost, true);
        RetireTexLocked(dev, g_gpu.io.shot_backup, true);
        RetireTexLocked(dev, g_gpu.io.inv_src, true);
        RetireTexLocked(dev, g_gpu.io.inv_out, true);

        for (int s = 0; s < 2; ++s) {
            if (!CreateTex(dev, w, h, norm_fmt,
                           resource_usage::shader_resource | resource_usage::copy_dest | resource_usage::copy_source,
                           resource_usage::shader_resource, true, false, g_gpu.io.src[s],
                           s == 0 ? "FO32_IoSrc0" : "FO32_IoSrc1")) {
                DestroyResolutionTexturesLocked(dev, true);
                return false;
            }
        }
        if (!CreateTex(dev, w, h, norm_fmt,
                       resource_usage::unordered_access | resource_usage::copy_source | resource_usage::copy_dest,
                       resource_usage::unordered_access, false, true, g_gpu.io.out_boost, "FO32_OutBoost")) {
            DestroyResolutionTexturesLocked(dev, true);
            return false;
        }
        g_gpu.io.width = w;
        g_gpu.io.height = h;
        g_gpu.io.fmt = norm_fmt;
        g_gpu.io.last_captured_slot = -1;
        g_gpu.io.next_capture_slot = 0;
        g_gpu.io.slot_fence_token[0] = 0;
        g_gpu.io.slot_fence_token[1] = 0;
        g_gpu.io.slot_fence_val[0] = 0;
        g_gpu.io.slot_fence_val[1] = 0;
        g_gpu.io.slot_needs_post_signal[0] = false;
        g_gpu.io.slot_needs_post_signal[1] = false;
        g_gpu.io.slot_reader_token[0] = 0;
        g_gpu.io.slot_reader_token[1] = 0;
        g_gpu.io.slot_reader_val[0] = 0;
        g_gpu.io.slot_reader_val[1] = 0;
        g_gpu.io.slot_valid[0] = false;
        g_gpu.io.slot_valid[1] = false;
        UpdateAnyPostSubmitPendingLocked();
    }

    return true;
}

// ============================================================================
// 5. DX12 Command-List State Tracking + Native Frame Pre-FG Detector (Fix #2)
// ============================================================================

struct TrackedConst {
    uint32_t param      = 0;
    uint64_t dirty_mask = 0; // Bit i == 1 iff DWORD i (0..63) was written since last root-sig/reset
    std::array<uint32_t, 64> values{};
};

struct TrackedRootDesc {
    uint32_t        param = 0;
    descriptor_type type  = descriptor_type::constant_buffer;
    buffer_range    range{};
    resource_view   view{ 0 };
};

static constexpr uint32_t kMaxTrackedTables    = 64;
static constexpr uint32_t kMaxTrackedRootDescs = 16;

struct __declspec(uuid("B4F03206-7E3A-4C9E-9A1B-3C8F0D2E1001")) CmdTrack {
    bool tracked_from_reset = false;
    uint64_t tracking_epoch = 0;
    uint8_t cl_direct_state = 0; // 0=unknown, 1=non-direct, 2=direct (immutable per D3D12 command list)
    pipeline_layout gfx_root_layout{ 0 };
    pipeline_layout comp_root_layout{ 0 };
    uint64_t gfx_table_mask  = 0;
    uint64_t comp_table_mask = 0;
    std::array<descriptor_table, kMaxTrackedTables> gfx_tables{};
    std::array<descriptor_table, kMaxTrackedTables> comp_tables{};
    std::array<TrackedConst, 8> gfx_consts{};
    std::array<TrackedConst, 8> comp_consts{};
    uint32_t gfx_const_count  = 0;
    uint32_t comp_const_count = 0;
    std::array<TrackedRootDesc, kMaxTrackedRootDescs> gfx_root_descs{};
    std::array<TrackedRootDesc, kMaxTrackedRootDescs> comp_root_descs{};
    uint32_t gfx_root_desc_count  = 0;
    uint32_t comp_root_desc_count = 0;

    descriptor_table last_view_table{ 0 };
    uint64_t         view_heap_handle  = 0;
    uint64_t         view_heap_gpu_beg = 0;
    uint64_t         view_heap_gpu_end = 0;

    descriptor_table last_sampler_table{ 0 };
    uint64_t         sampler_heap_handle  = 0;
    uint64_t         sampler_heap_gpu_beg = 0;
    uint64_t         sampler_heap_gpu_end = 0;

    pipeline gfx_pipeline{ 0 };
    pipeline comp_pipeline{ 0 };
    pipeline rt_pipeline{ 0 };
    pipeline_stage last_bound_stage = static_cast<pipeline_stage>(0);
    static constexpr uint32_t kLocalCacheSlots = 8;
    std::array<uint64_t, kLocalCacheSlots> pipe_cache_key{};
    std::array<uint8_t, kLocalCacheSlots>  pipe_cache_is_comp{};
    uint64_t pipe_cache_epoch = 0;
    std::array<uint64_t, kLocalCacheSlots> view_cache_key{};
    std::array<uint64_t, kLocalCacheSlots> view_cache_res{};
    std::array<uint8_t, kLocalCacheSlots>  view_cache_hdr{};
    uint64_t view_cache_epoch = 0;

    std::array<resource_view, 8> curr_rtvs{};
    std::array<uint64_t, 8>      curr_rtv_res{};
    uint32_t      curr_rtv_count = 0;
    resource_view curr_dsv{ 0 };
    uint64_t      curr_dsv_res = 0;

    // Mid-frame vs end-of-frame tracking on this command list (lock-free fixed arrays)
    std::array<uint64_t, 8> written_fullres{};
    uint32_t written_fullres_count = 0;
    std::array<uint64_t, 8> rtv_written_fullres{};
    uint32_t rtv_written_fullres_count = 0;
    std::array<uint64_t, 8> transitioned_fullres{};
    uint32_t transitioned_fullres_count = 0;
    bool in_render_pass = false;
    bool wrote_swapchain_bb = false;
    bool pending_gpu_write  = false;
    int pending_src_slot = -1;
    int pending_ts_slot  = -1;
    uint64_t closed_exec_seq = 0;

    void ClearDescriptorHeaps() {
        last_view_table      = { 0 };
        view_heap_handle     = 0;
        view_heap_gpu_beg    = 0;
        view_heap_gpu_end    = 0;
        last_sampler_table   = { 0 };
        sampler_heap_handle  = 0;
        sampler_heap_gpu_beg = 0;
        sampler_heap_gpu_end = 0;
    }

    void Reset(bool active_now = true, uint64_t epoch = 0) {
        tracked_from_reset = active_now;
        tracking_epoch = active_now ? epoch : 0ull;
        gfx_root_layout  = { 0 };
        comp_root_layout = { 0 };
        gfx_table_mask   = 0;
        comp_table_mask  = 0;
        gfx_const_count  = 0;
        comp_const_count = 0;
        gfx_root_desc_count  = 0;
        comp_root_desc_count = 0;
        ClearDescriptorHeaps();
        gfx_pipeline  = { 0 };
        comp_pipeline = { 0 };
        rt_pipeline   = { 0 };
        last_bound_stage = static_cast<pipeline_stage>(0);
        pipe_cache_epoch = 0;
        view_cache_epoch = 0;
        curr_rtv_count = 0;
        curr_dsv = { 0 };
        curr_dsv_res = 0;
        written_fullres_count = 0;
        rtv_written_fullres_count = 0;
        transitioned_fullres_count = 0;
        in_render_pass = false;
        wrote_swapchain_bb = false;
        pending_gpu_write  = false;
        pending_src_slot = -1;
        pending_ts_slot  = -1;
        closed_exec_seq = 0;
    }

    void MarkWritten(uint64_t res_handle) {
        if (res_handle == 0) return;
        for (uint32_t i = 0; i < written_fullres_count; ++i)
            if (written_fullres[i] == res_handle) return;
        if (written_fullres_count < static_cast<uint32_t>(written_fullres.size()))
            written_fullres[written_fullres_count++] = res_handle;
    }

    bool WasWritten(uint64_t res_handle) const {
        for (uint32_t i = 0; i < written_fullres_count; ++i)
            if (written_fullres[i] == res_handle) return true;
        return false;
    }

    void MarkRtvWritten(uint64_t res_handle) {
        if (res_handle == 0) return;
        for (uint32_t i = 0; i < rtv_written_fullres_count; ++i)
            if (rtv_written_fullres[i] == res_handle) return;
        if (rtv_written_fullres_count < static_cast<uint32_t>(rtv_written_fullres.size()))
            rtv_written_fullres[rtv_written_fullres_count++] = res_handle;
    }

    bool WasRtvWritten(uint64_t res_handle) const {
        for (uint32_t i = 0; i < rtv_written_fullres_count; ++i)
            if (rtv_written_fullres[i] == res_handle) return true;
        return false;
    }

    void MarkTransitioned(uint64_t res_handle) {
        if (res_handle == 0) return;
        for (uint32_t i = 0; i < transitioned_fullres_count; ++i)
            if (transitioned_fullres[i] == res_handle) return;
        if (transitioned_fullres_count < static_cast<uint32_t>(transitioned_fullres.size()))
            transitioned_fullres[transitioned_fullres_count++] = res_handle;
    }

    bool WasTransitioned(uint64_t res_handle) const {
        for (uint32_t i = 0; i < transitioned_fullres_count; ++i)
            if (transitioned_fullres[i] == res_handle) return true;
        return false;
    }

    bool IsRtvBound(uint64_t res_handle) const {
        if (!res_handle) return false;
        for (uint32_t i = 0; i < curr_rtv_count; ++i)
            if (curr_rtv_res[i] == res_handle) return true;
        return false;
    }
};

inline bool TrackingActive() {
    return !t_in_addon_dispatch &&
           !g_enhanced_barriers_detected.load(std::memory_order_acquire) &&
           g_is_d3d12_fast.load(std::memory_order_acquire) &&
           g_hook_timing_fast.load(std::memory_order_acquire) == 0 &&
           g_addon_active_fast.load(std::memory_order_acquire);
}

inline bool IsTrackValid(const CmdTrack *tr) {
    return tr != nullptr &&
           tr->tracked_from_reset &&
           tr->tracking_epoch == g_tracking_epoch.load(std::memory_order_acquire);
}

std::shared_mutex g_res_mutex;
struct FullResInfo {
    uint32_t width  = 0;
    uint32_t height = 0;
    format   fmt    = format::unknown;
};
struct CachedViewInfo {
    uint64_t res = 0;
    bool     is_hdr_2d = false;
};
std::unordered_map<uint64_t, FullResInfo>           g_fullres_resources;
std::unordered_map<uint64_t, CachedViewInfo>        g_rtv_to_res;
std::unordered_map<uint64_t, std::vector<uint64_t>> g_res_to_views;
std::unordered_set<uint64_t>                        g_swapchain_backbuffers;
std::atomic<uint64_t>                               g_view_cache_epoch{ 1 };

void UpsertViewMappingLocked(uint64_t view_handle, const CachedViewInfo &next_info) {
    if (g_rtv_to_res.size() >= 65536u) {
        g_rtv_to_res.clear();
        g_res_to_views.clear();
        g_view_cache_epoch.fetch_add(1, std::memory_order_release);
    }
    auto existing = g_rtv_to_res.find(view_handle);
    if (existing != g_rtv_to_res.end()) {
        if (existing->second.res != next_info.res) {
            auto rvit = g_res_to_views.find(existing->second.res);
            if (rvit != g_res_to_views.end()) {
                auto &vec = rvit->second;
                vec.erase(std::remove(vec.begin(), vec.end(), view_handle), vec.end());
                if (vec.empty())
                    g_res_to_views.erase(rvit);
            }
            if (next_info.res != 0)
                g_res_to_views[next_info.res].push_back(view_handle);
            g_view_cache_epoch.fetch_add(1, std::memory_order_release);
        } else if (existing->second.is_hdr_2d != next_info.is_hdr_2d) {
            g_view_cache_epoch.fetch_add(1, std::memory_order_release);
        }
        existing->second = next_info;
    } else {
        g_rtv_to_res[view_handle] = next_info;
        if (next_info.res != 0)
            g_res_to_views[next_info.res].push_back(view_handle);
    }
}

void EraseViewMappingLocked(uint64_t view_handle) {
    auto it = g_rtv_to_res.find(view_handle);
    if (it == g_rtv_to_res.end()) return;
    auto rvit = g_res_to_views.find(it->second.res);
    if (rvit != g_res_to_views.end()) {
        auto &vec = rvit->second;
        vec.erase(std::remove(vec.begin(), vec.end(), view_handle), vec.end());
        if (vec.empty())
            g_res_to_views.erase(rvit);
    }
    g_rtv_to_res.erase(it);
    g_view_cache_epoch.fetch_add(1, std::memory_order_release);
}

std::shared_mutex            g_pipe_mutex;
std::unordered_set<uint64_t> g_compute_pipelines;
std::atomic<uint64_t>        g_pipe_cache_epoch{ 1 };

bool IsD3D12ComputePipeline(uint64_t pipe_handle) {
    if (!pipe_handle) return false;
    std::shared_lock<std::shared_mutex> lock(g_pipe_mutex);
    return g_compute_pipelines.find(pipe_handle) != g_compute_pipelines.end();
}

using fo32_prefg::CandidateScore;
using fo32_prefg::D3D12HeapSnapshot;
using fo32_prefg::DerivedReplayTarget;
using fo32_prefg::EmitSafeBarrier;
using fo32_prefg::EmitSafeBarrierPair;
using fo32_prefg::EmitSafeBarriers;
using fo32_prefg::HudlessLeafDiag;
using fo32_prefg::HudlessReplayStats;
using fo32_prefg::IsD3D12DirectCommandList;
using fo32_prefg::IsFullSubresourceCopy;
using fo32_prefg::ProxyDetectorState;
using fo32_prefg::RestoreD3D12DescriptorHeaps;
using fo32_prefg::SnapshotD3D12DescriptorHeaps;

// Bypass ReShade's DX11 barrier() completely (D3D11CSBackup::UnbindAllCS already resolves CS
// SRV/UAV hazards and avoids ~5,000 COM calls/frame + unbinding game VS/GS/PS SRVs).
inline bool IsD3D12BarrierCmd(command_list *cmd) {
    if (!cmd) return false;
    device *dev = cmd->get_device();
    return dev != nullptr && dev->get_api() == device_api::d3d12;
}

inline void EmitD3D12Barriers(command_list *cmd, uint32_t count, const resource *resources,
                              const resource_usage *old_states, const resource_usage *new_states) {
    if (IsD3D12BarrierCmd(cmd))
        EmitSafeBarriers(cmd, count, resources, old_states, new_states);
}

inline void EmitD3D12Barrier(command_list *cmd, resource res,
                             resource_usage old_state, resource_usage new_state) {
    if (IsD3D12BarrierCmd(cmd))
        EmitSafeBarrier(cmd, res, old_state, new_state);
}

inline void EmitD3D12BarrierPair(command_list *cmd,
                                 resource r0, resource_usage o0, resource_usage n0,
                                 resource r1, resource_usage o1, resource_usage n1) {
    if (IsD3D12BarrierCmd(cmd))
        EmitSafeBarrierPair(cmd, r0, o0, n0, r1, o1, n1);
}

ProxyDetectorState g_det;

void ResetPreFgCycleOnSettingTransition(bool timing_changed, bool allow_unlocked_fallback) {
    bool evicted_shot = false;
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.ResetActiveCycleKeepRingLocked(GetSteadyNowMs(), allow_unlocked_fallback);
        evicted_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
    }
    if (evicted_shot)
        g_shot_ctrl.ReleaseCleanSlotClaim();
    if (timing_changed)
        g_gpu.running_prefg.store(false, std::memory_order_release);
}

void RecordFullResRtvDraw(CmdTrack *tr, uint64_t res_handle) {
    if (!res_handle || !TrackingActive()) return;
    bool is_swapchain_bb = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        if (g_swapchain_backbuffers.find(res_handle) != g_swapchain_backbuffers.end()) {
            is_swapchain_bb = true;
        } else {
            auto it = g_fullres_resources.find(res_handle);
            if (it == g_fullres_resources.end()) return;
            const uint32_t bw  = g_gpu.bb_width.load(std::memory_order_acquire);
            const uint32_t bh  = g_gpu.bb_height.load(std::memory_order_acquire);
            const format   bbf = NormalizeColorViewFormat(static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire)));
            if (bw == 0 || bh == 0 || !IsSwapchainHdrFormat(bbf) ||
                it->second.width != bw || it->second.height != bh ||
                !IsSwapchainHdrFormat(it->second.fmt))
                return;
        }
    }
    if (is_swapchain_bb) {
        if (tr) {
            tr->wrote_swapchain_bb = true;
            g_det.NoteSwapchainBackbufferDraw(*tr);
        } else {
            g_det.NoteSwapchainBackbufferDraw(nullptr, 0u);
        }
        return;
    }
    if (g_det.MayBeLockedRingFast(res_handle) || g_det.MayBeBoostedFast(res_handle)) {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.NoteRtvDrawOnRingLocked(res_handle, tr && tr->WasTransitioned(res_handle));
    }
    if (tr) {
        tr->MarkWritten(res_handle);
        tr->MarkRtvWritten(res_handle);
        if (tr->transitioned_fullres_count == 0)
            return;
        bool has_earlier = false;
        for (uint32_t i = 0; i < tr->transitioned_fullres_count; ++i) {
            if (tr->transitioned_fullres[i] != res_handle) {
                has_earlier = true;
                break;
            }
        }
        if (!has_earlier) return;
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        uint32_t write_idx = 0;
        for (uint32_t i = 0; i < tr->transitioned_fullres_count; ++i) {
            const uint64_t earlier = tr->transitioned_fullres[i];
            if (earlier != res_handle) {
                g_det.DisqualifyEarlierLocked(earlier, /*allow_permanent_midframe=*/true);
                g_det.transitioned_this_frame.erase(earlier);
                g_det.executed_transitions_this_frame.erase(earlier);
            } else {
                tr->transitioned_fullres[write_idx++] = earlier;
            }
        }
        tr->transitioned_fullres_count = write_idx;
        return;
    }

    if (!g_det.has_transitioned_this_frame.load(std::memory_order_relaxed) &&
        !g_det.has_executed_transitions.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> dlock(g_det.mutex);
    g_det.NoteFullResActivityLocked(res_handle);
}

void RecordFullResCopyWrite(command_list *cmd, CmdTrack *tr, uint64_t source_handle, uint64_t dest_handle,
                            const subresource_box *src_box = nullptr, const subresource_box *dst_box = nullptr,
                            uint32_t src_subresource = 0u, uint32_t dst_subresource = 0u) {
    if (!dest_handle || !TrackingActive()) return;
    bool dest_fullres = false;
    uint32_t copy_bw = 0;
    uint32_t copy_bh = 0;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        if (g_swapchain_backbuffers.find(dest_handle) != g_swapchain_backbuffers.end()) {
            rlock.unlock();
            g_det.NoteBackbufferCopy(source_handle, dest_handle);
            return;
        }
        auto it = g_fullres_resources.find(dest_handle);
        if (it != g_fullres_resources.end()) {
            const uint32_t bw  = g_gpu.bb_width.load(std::memory_order_acquire);
            const uint32_t bh  = g_gpu.bb_height.load(std::memory_order_acquire);
            const format   bbf = NormalizeColorViewFormat(static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire)));
            dest_fullres = (bw != 0 && bh != 0 && IsSwapchainHdrFormat(bbf) &&
                            it->second.width == bw && it->second.height == bh &&
                            IsSwapchainHdrFormat(it->second.fmt));
            copy_bw = bw;
            copy_bh = bh;
        }
    }
    if (!dest_fullres) return;
    const bool is_full_copy = IsFullSubresourceCopy(src_box, dst_box, src_subresource, dst_subresource, copy_bw, copy_bh);
    if (g_det.HandleCopyWrite(cmd, source_handle, dest_handle, is_full_copy,
                              /*allow_derived_tracking=*/true, IsDiagLogActive(), "FO32U2P_EOTF_PreFG"))
        return;

    if (tr)
        tr->MarkWritten(dest_handle);
}

void OnInitResource(device *dev, const resource_desc &desc, const subresource_data *, resource_usage, resource res) {
    if (t_in_addon_dispatch || !res.handle || !IsD3D12Device(dev) || IsOtherDevice(dev)) return;
    if (desc.type != resource_type::texture_2d || desc.texture.samples > 1) return;
    if (desc.texture.width < 640 || desc.texture.height < 360) return;
    if (!IsSwapchainHdrFormat(desc.texture.format)) return;

    // Exclude our own internally created resources
    {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        if (IsOwnInternalTextureHandleLocked(res.handle))
            return;
    }
    std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
    g_fullres_resources[res.handle] = { desc.texture.width, desc.texture.height, desc.texture.format };
}

void OnDestroyResource(device *dev, resource res) {
    if (t_in_addon_dispatch || !res.handle || IsOtherDevice(dev)) return;
    const uint64_t rh = res.handle;

    // O(1) lock-free / shared-lock pre-filter: skips 99.9% of transient buffers & small textures
    // without acquiring g_gpu.mutex, unique_lock<g_res_mutex>, or g_det.mutex.
    const bool maybe_gpu_view = g_gpu.MayHaveTargetViewFast(rh);
    bool in_fullres = false;
    bool in_views   = false;
    if (g_is_d3d12_fast.load(std::memory_order_acquire)) {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        in_fullres = (g_fullres_resources.find(rh) != g_fullres_resources.end());
        in_views   = (g_res_to_views.find(rh) != g_res_to_views.end());
    }
    const bool maybe_det = in_fullres ||
                           g_det.MayBeLockedRingFast(rh) ||
                           g_det.MayBeBoostedFast(rh) ||
                           g_det.MayBeDerivedFast(rh);
    if (!maybe_gpu_view && !in_fullres && !in_views && !maybe_det)
        return;

    if (maybe_gpu_view) {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        bool erased_cache = false;
        auto sit = g_gpu.target_srv_cache.find(rh);
        if (sit != g_gpu.target_srv_cache.end()) {
            if (sit->second.handle)
                RetireResourceViewLocked(dev, sit->second, true);
            g_gpu.target_srv_cache.erase(sit);
            erased_cache = true;
        }
        auto uit = g_gpu.target_uav_cache.find(rh);
        if (uit != g_gpu.target_uav_cache.end()) {
            if (uit->second.handle)
                RetireResourceViewLocked(dev, uit->second, true);
            g_gpu.target_uav_cache.erase(uit);
            erased_cache = true;
        }
        if (erased_cache)
            g_gpu.RefreshTargetCacheFastLocked();
    }
    if (in_fullres || in_views) {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_fullres_resources.erase(rh);
        auto rvit = g_res_to_views.find(rh);
        if (rvit != g_res_to_views.end()) {
            for (uint64_t vh : rvit->second) {
                auto vit = g_rtv_to_res.find(vh);
                if (vit != g_rtv_to_res.end() && vit->second.res == rh)
                    g_rtv_to_res.erase(vit);
            }
            g_res_to_views.erase(rvit);
            g_view_cache_epoch.fetch_add(1, std::memory_order_release);
        }
    }
    if (maybe_det) {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.OnDestroyResourceLocked(rh);
    }
}

void OnInitResourceView(device *dev, resource res, resource_usage usage, const resource_view_desc &, resource_view view) {
    if (t_in_addon_dispatch || !res.handle || !view.handle || !dev || dev->get_api() != device_api::d3d12 || IsOtherDevice(dev)) return;
    const bool is_rt_or_ds =
        ((usage & (resource_usage::render_target | resource_usage::depth_stencil | resource_usage::depth_stencil_write)) != resource_usage::undefined);
    bool tracked = false;
    bool had_existing_view = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        tracked = (g_fullres_resources.find(res.handle) != g_fullres_resources.end());
        if (!tracked && !is_rt_or_ds)
            had_existing_view = (g_rtv_to_res.find(view.handle) != g_rtv_to_res.end());
    }
    if (!tracked && is_rt_or_ds) {
        const resource_desc desc = dev->get_resource_desc(res);
        if (desc.type == resource_type::texture_2d && desc.texture.samples <= 1 &&
            desc.texture.width >= 640 && desc.texture.height >= 360 &&
            IsSwapchainHdrFormat(desc.texture.format)) {
            bool is_internal = false;
            {
                std::lock_guard<std::mutex> glock(g_gpu.mutex);
                is_internal = IsOwnInternalTextureHandleLocked(res.handle);
            }
            if (!is_internal) {
                std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
                g_fullres_resources[res.handle] = { desc.texture.width, desc.texture.height, desc.texture.format };
                tracked = true;
            }
        }
    }
    if (tracked || is_rt_or_ds) {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        UpsertViewMappingLocked(view.handle, CachedViewInfo{ res.handle, tracked });
    } else if (had_existing_view) {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        EraseViewMappingLocked(view.handle);
    }
}

CachedViewInfo ResolveViewInfo(device *dev, resource_view view, CmdTrack *tr = nullptr) {
    if (!view.handle) return {};
    const uint64_t vepoch = g_view_cache_epoch.load(std::memory_order_acquire);
    const uint32_t vslot = static_cast<uint32_t>((view.handle ^ (view.handle >> 6) ^ (view.handle >> 13)) & (CmdTrack::kLocalCacheSlots - 1u));
    if (tr) {
        if (tr->view_cache_epoch == vepoch) {
            if (tr->view_cache_key[vslot] == view.handle)
                return CachedViewInfo{ tr->view_cache_res[vslot], tr->view_cache_hdr[vslot] != 0 };
        } else {
            tr->view_cache_key.fill(0);
            tr->view_cache_epoch = vepoch;
        }
    }
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        auto it = g_rtv_to_res.find(view.handle);
        if (it != g_rtv_to_res.end()) {
            if (tr) {
                tr->view_cache_key[vslot] = view.handle;
                tr->view_cache_res[vslot] = it->second.res;
                tr->view_cache_hdr[vslot] = it->second.is_hdr_2d ? 1u : 0u;
            }
            return it->second;
        }
    }
    if (!dev) return {};
    const resource res = dev->get_resource_from_view(view);
    if (!res.handle) return {};
    const resource_desc desc = dev->get_resource_desc(res);
    bool is_hdr_2d = false;
    if (desc.type == resource_type::texture_2d && desc.texture.samples <= 1 &&
        desc.texture.width >= 640 && desc.texture.height >= 360 &&
        IsSwapchainHdrFormat(desc.texture.format)) {
        bool is_internal = false;
        {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            is_internal = IsOwnInternalTextureHandleLocked(res.handle);
        }
        is_hdr_2d = !is_internal;
    }
    const CachedViewInfo info{ res.handle, is_hdr_2d };
    {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        if (is_hdr_2d)
            g_fullres_resources[res.handle] = { desc.texture.width, desc.texture.height, desc.texture.format };
        UpsertViewMappingLocked(view.handle, info);
    }
    if (tr && tr->view_cache_epoch == g_view_cache_epoch.load(std::memory_order_acquire)) {
        tr->view_cache_key[vslot] = view.handle;
        tr->view_cache_res[vslot] = info.res;
        tr->view_cache_hdr[vslot] = info.is_hdr_2d ? 1u : 0u;
    }
    return info;
}

CmdTrack *FindCmdTrack(command_list *cmd) {
    return cmd ? cmd->get_private_data<CmdTrack>() : nullptr;
}

void ReleaseUnsubmittedTsSlot(CmdTrack *tr) {
    if (!tr || tr->pending_ts_slot < 0) return;
    const int slot = tr->pending_ts_slot;
    tr->pending_ts_slot = -1;
    if (slot < static_cast<int>(GpuState::kTsSlots)) {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        if (g_gpu.ts_in_flight[slot] && g_gpu.ts_fence_val[slot] == 0) {
            g_gpu.ts_in_flight[slot] = false;
            g_gpu.ts_fence_token[slot] = 0;
            g_gpu.ts_fence_val[slot] = 0;
            g_gpu.ts_needs_post_signal[slot] = false;
            UpdateAnyPostSubmitPendingLocked();
        }
    }
}

void OnInitCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    const bool active = TrackingActive();
    const uint64_t epoch = g_tracking_epoch.load(std::memory_order_acquire);
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>())
        tr->Reset(active, epoch);
    else if (CmdTrack *ntr = cmd->create_private_data<CmdTrack>())
        ntr->Reset(active, epoch);
}

void OnCloseCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>())
        tr->closed_exec_seq = g_exec_batch_seq.load(std::memory_order_acquire);
}

void OnResetCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    const bool active = TrackingActive();
    const uint64_t epoch = g_tracking_epoch.load(std::memory_order_acquire);
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>()) {
        ReleaseUnsubmittedTsSlot(tr);
        tr->Reset(active, epoch);
    } else if (CmdTrack *ntr = cmd->create_private_data<CmdTrack>()) {
        ntr->Reset(active, epoch);
    }
}

void OnDestroyCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>())
        ReleaseUnsubmittedTsSlot(tr);
    cmd->destroy_private_data<CmdTrack>();
}

void OnInitPipeline(device *dev, pipeline_layout, uint32_t subobject_count,
                    const pipeline_subobject *subobjects, pipeline pipe) {
    if (t_in_addon_dispatch || !dev || dev->get_api() != device_api::d3d12 || IsOtherDevice(dev) || !subobjects || !pipe.handle)
        return;
    bool is_compute = false;
    for (uint32_t i = 0; i < subobject_count; ++i) {
        if (subobjects[i].type == pipeline_subobject_type::compute_shader && subobjects[i].data) {
            const auto *cs = static_cast<const shader_desc *>(subobjects[i].data);
            if (cs->code && cs->code_size > 0) {
                is_compute = true;
                break;
            }
        }
    }
    if (is_compute) {
        std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
        g_compute_pipelines.insert(pipe.handle);
        g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
    }
}

void OnDestroyPipeline(device *, pipeline pipe) {
    if (!pipe.handle) return;
    std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
    if (g_compute_pipelines.erase(pipe.handle) > 0)
        g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
}

inline bool IsCmdDirectCached(command_list *cmd, CmdTrack *tr) {
    if (tr) {
        if (tr->cl_direct_state != 0)
            return tr->cl_direct_state == 2;
        const bool direct = IsD3D12DirectCommandList(cmd);
        tr->cl_direct_state = direct ? 2 : 1;
        return direct;
    }
    return IsD3D12DirectCommandList(cmd);
}

void OnBindPipeline(command_list *cmd, pipeline_stage stages, pipeline pipe) {
    if (!TrackingActive() || !cmd) return;
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;
    if (!pipe.handle) {
        tr->gfx_pipeline = { 0 };
        tr->comp_pipeline = { 0 };
        tr->rt_pipeline = { 0 };
        tr->last_bound_stage = static_cast<pipeline_stage>(0);
        return;
    }
    device *dev = cmd->get_device();
    if (dev && dev->get_api() == device_api::d3d12) {
        if (stages == pipeline_stage::all_ray_tracing) {
            tr->rt_pipeline = pipe;
            tr->last_bound_stage = pipeline_stage::all_ray_tracing;
        } else {
            bool is_comp = false;
            const uint64_t pepoch = g_pipe_cache_epoch.load(std::memory_order_acquire);
            const uint32_t slot = static_cast<uint32_t>((pipe.handle ^ (pipe.handle >> 6) ^ (pipe.handle >> 13)) & (CmdTrack::kLocalCacheSlots - 1u));
            if (tr->pipe_cache_epoch == pepoch && tr->pipe_cache_key[slot] == pipe.handle) {
                is_comp = (tr->pipe_cache_is_comp[slot] != 0);
            } else {
                if (tr->pipe_cache_epoch != pepoch) {
                    tr->pipe_cache_key.fill(0);
                    tr->pipe_cache_epoch = pepoch;
                }
                is_comp = IsD3D12ComputePipeline(pipe.handle);
                if (tr->pipe_cache_epoch == g_pipe_cache_epoch.load(std::memory_order_acquire)) {
                    tr->pipe_cache_key[slot] = pipe.handle;
                    tr->pipe_cache_is_comp[slot] = is_comp ? 1u : 0u;
                }
            }
            if (is_comp) {
                tr->comp_pipeline = pipe;
                tr->last_bound_stage = pipeline_stage::all_compute;
            } else {
                tr->gfx_pipeline = pipe;
                tr->last_bound_stage = pipeline_stage::all_graphics;
            }
        }
        return;
    }
    if ((stages & pipeline_stage::all_compute) == pipeline_stage::all_compute) {
        tr->comp_pipeline = pipe;
        tr->last_bound_stage = pipeline_stage::all_compute;
    } else if ((stages & pipeline_stage::all_ray_tracing) != static_cast<pipeline_stage>(0)) {
        tr->rt_pipeline = pipe;
        tr->last_bound_stage = pipeline_stage::all_ray_tracing;
    } else if ((stages & pipeline_stage::all_graphics) != static_cast<pipeline_stage>(0)) {
        tr->gfx_pipeline = pipe;
        tr->last_bound_stage = pipeline_stage::all_graphics;
    }
}

void InvalidateTablesOutsideRange(uint64_t &mask,
                                  const std::array<descriptor_table, kMaxTrackedTables> &tables,
                                  uint64_t keep_beg0, uint64_t keep_end0,
                                  uint64_t keep_beg1, uint64_t keep_end1) {
    uint64_t m = mask;
    while (m != 0) {
        const uint32_t slot = static_cast<uint32_t>(std::countr_zero(m));
        m &= (m - 1);
        const uint64_t h = tables[slot].handle;
        const bool in0 = (keep_end0 > keep_beg0) && (h >= keep_beg0 && h < keep_end0);
        const bool in1 = (keep_end1 > keep_beg1) && (h >= keep_beg1 && h < keep_end1);
        if (!in0 && !in1)
            mask &= ~(1ull << slot);
    }
}

void TrackDescriptorTableHeap(device *dev, CmdTrack *tr, descriptor_table t) {
    if (!t.handle || !dev || !tr) return;

    if ((t.handle & 0xF000000000000000ull) != 0xF000000000000000ull) {
        if (tr->view_heap_gpu_end > tr->view_heap_gpu_beg &&
            t.handle >= tr->view_heap_gpu_beg && t.handle < tr->view_heap_gpu_end) {
            tr->last_view_table = t;
            return;
        }
        if (tr->sampler_heap_gpu_end > tr->sampler_heap_gpu_beg &&
            t.handle >= tr->sampler_heap_gpu_beg && t.handle < tr->sampler_heap_gpu_end) {
            tr->last_sampler_table = t;
            return;
        }
    }

    descriptor_heap dh{ 0 };
    dev->get_descriptor_heap_offset(t, 0, 0, &dh, nullptr);
    if (!dh.handle) return;

    auto *raw_heap = reinterpret_cast<ID3D12DescriptorHeap *>(dh.handle);
    const D3D12_DESCRIPTOR_HEAP_DESC hdesc = raw_heap->GetDesc();
    uint64_t beg = 0;
    uint64_t end = 0;
    if ((hdesc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0 && dev->get_native() != 0) {
        auto *raw_dev = reinterpret_cast<ID3D12Device *>(dev->get_native());
        const uint64_t inc = raw_dev->GetDescriptorHandleIncrementSize(hdesc.Type);
        beg = raw_heap->GetGPUDescriptorHandleForHeapStart().ptr;
        end = beg + static_cast<uint64_t>(hdesc.NumDescriptors) * inc;
    }

    if (hdesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const bool heap_changed = (tr->view_heap_handle != 0 && tr->view_heap_handle != dh.handle);
        tr->last_view_table = t;
        tr->view_heap_handle = dh.handle;
        tr->view_heap_gpu_beg = beg;
        tr->view_heap_gpu_end = end;
        if (heap_changed && end > beg) {
            InvalidateTablesOutsideRange(tr->gfx_table_mask, tr->gfx_tables,
                                         beg, end, tr->sampler_heap_gpu_beg, tr->sampler_heap_gpu_end);
            InvalidateTablesOutsideRange(tr->comp_table_mask, tr->comp_tables,
                                         beg, end, tr->sampler_heap_gpu_beg, tr->sampler_heap_gpu_end);
        }
    } else if (hdesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        const bool heap_changed = (tr->sampler_heap_handle != 0 && tr->sampler_heap_handle != dh.handle);
        tr->last_sampler_table = t;
        tr->sampler_heap_handle = dh.handle;
        tr->sampler_heap_gpu_beg = beg;
        tr->sampler_heap_gpu_end = end;
        if (heap_changed && end > beg) {
            InvalidateTablesOutsideRange(tr->gfx_table_mask, tr->gfx_tables,
                                         tr->view_heap_gpu_beg, tr->view_heap_gpu_end, beg, end);
            InvalidateTablesOutsideRange(tr->comp_table_mask, tr->comp_tables,
                                         tr->view_heap_gpu_beg, tr->view_heap_gpu_end, beg, end);
        }
    }
}

void InvalidateTransitionedRenderTargets(device *dev, CmdTrack *tr, uint32_t count,
                                         const resource *resources, const resource_usage *new_states) {
    if (!tr || !resources || !new_states || count == 0) return;
    if (tr->curr_rtv_count == 0 && tr->curr_dsv.handle == 0) return;
    (void)dev;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t rh = resources[i].handle;
        if (!rh) continue;
        const resource_usage n = new_states[i];

        if (tr->curr_rtv_count > 0 &&
            (n == resource_usage::present || (n & resource_usage::render_target) == resource_usage::undefined)) {
            for (uint32_t r = 0; r < tr->curr_rtv_count; ++r) {
                if (tr->curr_rtv_res[r] == rh) {
                    tr->curr_rtv_count = 0;
                    break;
                }
            }
        }

        if (tr->curr_dsv.handle != 0 &&
            (n & (resource_usage::depth_stencil | resource_usage::depth_stencil_write)) == resource_usage::undefined) {
            if (tr->curr_dsv_res == rh) {
                tr->curr_dsv = { 0 };
                tr->curr_dsv_res = 0;
            }
        }
    }
}

void OnBindDescriptorTables(command_list *cmd, shader_stage stages, pipeline_layout layout,
                            uint32_t first, uint32_t count, const descriptor_table *tables,
                            uint32_t, const uint32_t *) {
    if (!TrackingActive() || !cmd) return;
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    device *dev = cmd->get_device();
    const bool is_d3d12 = dev && (dev->get_api() == device_api::d3d12);

    // ClearState() fires layout == {0}, count == 0; heap-only binds fire layout == {0}, count > 0.
    if (!layout.handle) {
        if (count > 0 && tables && is_d3d12) {
            tr->ClearDescriptorHeaps();
            for (uint32_t i = 0; i < count; ++i)
                TrackDescriptorTableHeap(dev, tr, tables[i]);
            InvalidateTablesOutsideRange(tr->gfx_table_mask, tr->gfx_tables,
                                         tr->view_heap_gpu_beg, tr->view_heap_gpu_end,
                                         tr->sampler_heap_gpu_beg, tr->sampler_heap_gpu_end);
            InvalidateTablesOutsideRange(tr->comp_table_mask, tr->comp_tables,
                                         tr->view_heap_gpu_beg, tr->view_heap_gpu_end,
                                         tr->sampler_heap_gpu_beg, tr->sampler_heap_gpu_end);
        } else if (stages == shader_stage::all && count == 0) {
            tr->ClearDescriptorHeaps();
            tr->gfx_root_layout      = { 0 };
            tr->gfx_table_mask       = 0;
            tr->gfx_const_count      = 0;
            tr->gfx_root_desc_count  = 0;
            tr->comp_root_layout     = { 0 };
            tr->comp_table_mask      = 0;
            tr->comp_const_count     = 0;
            tr->comp_root_desc_count = 0;
        }
        return;
    }

    if (is_d3d12 && count > 0 && tables) {
        for (uint32_t i = 0; i < count; ++i)
            TrackDescriptorTableHeap(dev, tr, tables[i]);
    }

    if ((stages & shader_stage::all_graphics) != static_cast<shader_stage>(0)) {
        if (count == 0 || tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout     = layout;
            tr->gfx_table_mask      = 0;
            tr->gfx_const_count     = 0;
            tr->gfx_root_desc_count = 0;
        }
        if (count > 0 && tables) {
            for (uint32_t i = 0; i < count && (first + i) < kMaxTrackedTables; ++i) {
                tr->gfx_tables[first + i] = tables[i];
                tr->gfx_table_mask |= (1ull << (first + i));
            }
        }
    }
    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != static_cast<shader_stage>(0)) {
        if (count == 0 || tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout     = layout;
            tr->comp_table_mask      = 0;
            tr->comp_const_count     = 0;
            tr->comp_root_desc_count = 0;
        }
        if (count > 0 && tables) {
            for (uint32_t i = 0; i < count && (first + i) < kMaxTrackedTables; ++i) {
                tr->comp_tables[first + i] = tables[i];
                tr->comp_table_mask |= (1ull << (first + i));
            }
        }
    }
}

void RecordTrackedConstants(std::array<TrackedConst, 8> &arr, uint32_t &cnt,
                            uint32_t param, uint32_t first, uint32_t count, const void *values) {
    if (!values || count == 0 || first >= 64u) return;
    const uint32_t end = std::min<uint32_t>(first + count, 64u);
    const uint32_t copy_count = end - first;
    const uint64_t span_mask = (copy_count >= 64u)
        ? ~0ull
        : (((1ull << copy_count) - 1ull) << first);
    TrackedConst *slot = nullptr;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (arr[i].param == param) { slot = &arr[i]; break; }
    }
    if (!slot) {
        if (cnt >= 8u) return;
        slot = &arr[cnt++];
        slot->param      = param;
        slot->dirty_mask = span_mask;
    } else {
        slot->dirty_mask |= span_mask;
    }
    std::memcpy(slot->values.data() + first, values, copy_count * sizeof(uint32_t));
}

void OnPushConstants(command_list *cmd, shader_stage stages, pipeline_layout layout,
                     uint32_t param, uint32_t first, uint32_t count, const void *values) {
    if (!TrackingActive()) return;
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !layout.handle || !IsCmdDirectCached(cmd, tr)) return;
    if ((stages & shader_stage::all_graphics) != static_cast<shader_stage>(0)) {
        if (tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout     = layout;
            tr->gfx_table_mask      = 0;
            tr->gfx_const_count     = 0;
            tr->gfx_root_desc_count = 0;
        }
        RecordTrackedConstants(tr->gfx_consts, tr->gfx_const_count, param, first, count, values);
    }
    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != static_cast<shader_stage>(0)) {
        if (tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout     = layout;
            tr->comp_table_mask      = 0;
            tr->comp_const_count     = 0;
            tr->comp_root_desc_count = 0;
        }
        RecordTrackedConstants(tr->comp_consts, tr->comp_const_count, param, first, count, values);
    }
}

bool IsInlineRootDescriptorUpdate(const descriptor_table_update &update) {
    if (update.binding != 0 || update.count != 1 || !update.descriptors)
        return false;
    switch (update.type) {
    case descriptor_type::constant_buffer:
    case descriptor_type::shader_storage_buffer:
    case descriptor_type::buffer_shader_resource_view:
    case descriptor_type::shader_resource_view:
    case descriptor_type::buffer_unordered_access_view:
    case descriptor_type::unordered_access_view:
    case descriptor_type::acceleration_structure:
        return true;
    default:
        return false;
    }
}

void RecordTrackedRootDesc(std::array<TrackedRootDesc, kMaxTrackedRootDescs> &arr, uint32_t &cnt,
                           uint32_t param, const descriptor_table_update &update) {
    TrackedRootDesc entry{};
    entry.param = param;
    if (update.type == descriptor_type::constant_buffer ||
        update.type == descriptor_type::shader_storage_buffer) {
        entry.type  = descriptor_type::constant_buffer;
        entry.range = *static_cast<const buffer_range *>(update.descriptors);
    } else if (update.type == descriptor_type::buffer_unordered_access_view ||
               update.type == descriptor_type::unordered_access_view) {
        entry.type = descriptor_type::buffer_unordered_access_view;
        entry.view = *static_cast<const resource_view *>(update.descriptors);
    } else if (update.type == descriptor_type::acceleration_structure) {
        entry.type = descriptor_type::acceleration_structure;
        entry.view = *static_cast<const resource_view *>(update.descriptors);
    } else {
        entry.type = descriptor_type::buffer_shader_resource_view;
        entry.view = *static_cast<const resource_view *>(update.descriptors);
    }

    for (uint32_t i = 0; i < cnt; ++i) {
        if (arr[i].param == param) { arr[i] = entry; return; }
    }
    if (cnt < kMaxTrackedRootDescs)
        arr[cnt++] = entry;
}

void OnPushDescriptors(command_list *cmd, shader_stage stages, pipeline_layout layout,
                       uint32_t param, const descriptor_table_update &update) {
    if (!TrackingActive()) return;
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !layout.handle || !IsCmdDirectCached(cmd, tr)) return;

    const bool is_inline = IsInlineRootDescriptorUpdate(update);
    if ((stages & shader_stage::all_graphics) != static_cast<shader_stage>(0)) {
        if (tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout     = layout;
            tr->gfx_table_mask      = 0;
            tr->gfx_const_count     = 0;
            tr->gfx_root_desc_count = 0;
        }
        if (is_inline)
            RecordTrackedRootDesc(tr->gfx_root_descs, tr->gfx_root_desc_count, param, update);
    }
    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != static_cast<shader_stage>(0)) {
        if (tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout     = layout;
            tr->comp_table_mask      = 0;
            tr->comp_const_count     = 0;
            tr->comp_root_desc_count = 0;
        }
        if (is_inline)
            RecordTrackedRootDesc(tr->comp_root_descs, tr->comp_root_desc_count, param, update);
    }
}

void OnBindRenderTargets(command_list *cmd, uint32_t count, const resource_view *rtvs, resource_view dsv) {
    if (!TrackingActive()) return;
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;
    uint32_t n = rtvs ? std::min<uint32_t>(count, 8u) : 0u;
    device *dev = cmd->get_device();
    for (uint32_t i = 0; i < n; ++i) {
        tr->curr_rtvs[i] = rtvs[i];
        if (rtvs[i].handle != 0) {
            const CachedViewInfo vi = ResolveViewInfo(dev, rtvs[i], tr);
            tr->curr_rtv_res[i] = vi.res;
            if (vi.is_hdr_2d) RecordFullResRtvDraw(tr, vi.res);
        } else {
            tr->curr_rtv_res[i] = 0;
        }
    }
    // Trim trailing {0} null RTV handles (e.g. ClearState() passing 8 null RTVs),
    // and on D3D12 clamp to contiguous non-null prefix so OMSetRenderTargets never sees .ptr == 0.
    while (n > 0 && tr->curr_rtvs[n - 1].handle == 0)
        --n;
    if (dev && dev->get_api() == device_api::d3d12) {
        uint32_t valid_n = 0;
        while (valid_n < n && tr->curr_rtvs[valid_n].handle != 0)
            ++valid_n;
        n = valid_n;
    }
    tr->curr_rtv_count = n;
    tr->curr_dsv = dsv;
    tr->curr_dsv_res = (dsv.handle != 0) ? ResolveViewInfo(dev, dsv, tr).res : 0ull;
}

bool OnBeginRenderPass(command_list *cmd, uint32_t count, const render_pass_render_target_desc *rts,
                       const render_pass_depth_stencil_desc *ds, render_pass_flags) {
    if (t_in_addon_dispatch || !cmd || !IsD3D12Device(cmd->get_device()))
        return false;
    if (!TrackingActive()) {
        if (CmdTrack *tr = FindCmdTrack(cmd))
            tr->in_render_pass = true;
        return false;
    }
    CmdTrack *tr = FindCmdTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return false;
    tr->in_render_pass = true;
    uint32_t n = rts ? std::min<uint32_t>(count, 8u) : 0u;
    device *dev = cmd->get_device();
    for (uint32_t i = 0; i < n; ++i) {
        tr->curr_rtvs[i] = rts[i].view;
        if (rts[i].view.handle != 0) {
            const CachedViewInfo vi = ResolveViewInfo(dev, rts[i].view, tr);
            tr->curr_rtv_res[i] = vi.res;
            if (vi.is_hdr_2d) RecordFullResRtvDraw(tr, vi.res);
        } else {
            tr->curr_rtv_res[i] = 0;
        }
    }
    while (n > 0 && tr->curr_rtvs[n - 1].handle == 0)
        --n;
    if (dev && dev->get_api() == device_api::d3d12) {
        uint32_t valid_n = 0;
        while (valid_n < n && tr->curr_rtvs[valid_n].handle != 0)
            ++valid_n;
        n = valid_n;
    }
    tr->curr_rtv_count = n;
    tr->curr_dsv = (ds && ds->view.handle) ? ds->view : resource_view{ 0 };
    tr->curr_dsv_res = (tr->curr_dsv.handle != 0) ? ResolveViewInfo(dev, tr->curr_dsv, tr).res : 0ull;
    return false;
}

bool OnEndRenderPass(command_list *cmd) {
    if (t_in_addon_dispatch || !cmd) return false;
    if (CmdTrack *tr = FindCmdTrack(cmd)) {
        tr->in_render_pass = false;
        tr->curr_rtv_count = 0;
        tr->curr_dsv = { 0 };
        tr->curr_dsv_res = 0;
    }
    return false;
}

bool OnCopyResource(command_list *cmd, resource source, resource dest) {
    if (!TrackingActive()) return false;
    if (dest.handle) RecordFullResCopyWrite(cmd, FindCmdTrack(cmd), source.handle, dest.handle);
    return false;
}

bool OnCopyTextureRegion(command_list *cmd, resource source, uint32_t src_subresource, const subresource_box *src_box,
                         resource dest, uint32_t dst_subresource, const subresource_box *dst_box, filter_mode) {
    if (!TrackingActive()) return false;
    if (dest.handle) RecordFullResCopyWrite(cmd, FindCmdTrack(cmd), source.handle, dest.handle,
                                            src_box, dst_box, src_subresource, dst_subresource);
    return false;
}

void ReplayTrackedTableRuns(command_list *cmd, shader_stage stage, pipeline_layout layout,
                            uint64_t mask, const std::array<descriptor_table, kMaxTrackedTables> &tables) {
    uint32_t slot = 0;
    while (slot < kMaxTrackedTables) {
        while (slot < kMaxTrackedTables && (mask & (1ull << slot)) == 0) ++slot;
        if (slot >= kMaxTrackedTables) break;
        const uint32_t run_start = slot;
        while (slot < kMaxTrackedTables && (mask & (1ull << slot)) != 0) ++slot;
        cmd->bind_descriptor_tables(stage, layout, run_start, slot - run_start, &tables[run_start]);
    }
}

void ReplayTrackedRootDescs(command_list *cmd, ID3D12GraphicsCommandList *raw_cl,
                            shader_stage stage, pipeline_layout layout,
                            const std::array<TrackedRootDesc, kMaxTrackedRootDescs> &arr, uint32_t cnt) {
    const bool is_gfx = (stage == shader_stage::all_graphics);
    for (uint32_t i = 0; i < cnt; ++i) {
        const auto &rd = arr[i];
        if (rd.type == descriptor_type::constant_buffer) {
            if (rd.range.buffer.handle != 0) {
                descriptor_table_update upd = {};
                upd.binding = 0; upd.count = 1;
                upd.type = descriptor_type::constant_buffer;
                upd.descriptors = &rd.range;
                cmd->push_descriptors(stage, layout, rd.param, upd);
            }
        } else if (rd.view.handle != 0) {
            if (is_gfx && rd.type == descriptor_type::buffer_unordered_access_view && raw_cl != nullptr) {
                // Avoid ReShade 6.8.0 graphics root UAV bug (`SetGraphicsRootShaderResourceView` typo).
                raw_cl->SetGraphicsRootUnorderedAccessView(rd.param, rd.view.handle);
            } else {
                descriptor_table_update upd = {};
                upd.binding = 0; upd.count = 1;
                upd.type = rd.type;
                upd.descriptors = &rd.view;
                cmd->push_descriptors(stage, layout, rd.param, upd);
            }
        }
    }
}

void ReplayTrackedConstants(command_list *cmd, shader_stage stage, pipeline_layout layout,
                            const std::array<TrackedConst, 8> &arr, uint32_t cnt) {
    for (uint32_t i = 0; i < cnt; ++i) {
        const auto &c = arr[i];
        uint64_t m = c.dirty_mask;
        while (m != 0) {
            const uint32_t run_start = static_cast<uint32_t>(std::countr_zero(m));
            const uint64_t shifted   = m >> run_start;
            const uint32_t run_len   = static_cast<uint32_t>(std::countr_one(shifted));
            cmd->push_constants(stage, layout, c.param, run_start, run_len, c.values.data() + run_start);
            if (run_start + run_len >= 64u)
                break;
            m &= ~(((1ull << run_len) - 1ull) << run_start);
        }
    }
}

uint64_t FilterTableMaskForActiveHeaps(
    device *dev, uint64_t mask,
    const std::array<descriptor_table, kMaxTrackedTables> &tables,
    const D3D12HeapSnapshot *heap_snap) {
    if (mask == 0 || !dev || !heap_snap || !heap_snap->probed || dev->get_native() == 0)
        return mask;
    auto *raw_dev = reinterpret_cast<ID3D12Device *>(dev->get_native());
    uint64_t beg[2] = { 0, 0 };
    uint64_t end[2] = { 0, 0 };
    for (int k = 0; k < 2; ++k) {
        ID3D12DescriptorHeap *h = heap_snap->heaps[k];
        if (!h) continue;
        const D3D12_DESCRIPTOR_HEAP_DESC hd = h->GetDesc();
        if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0)
            continue;
        const uint64_t inc = raw_dev->GetDescriptorHandleIncrementSize(hd.Type);
        beg[k] = h->GetGPUDescriptorHandleForHeapStart().ptr;
        end[k] = beg[k] + static_cast<uint64_t>(hd.NumDescriptors) * inc;
    }
    uint64_t filtered = mask;
    uint64_t m = mask;
    while (m != 0) {
        const uint32_t slot = static_cast<uint32_t>(std::countr_zero(m));
        m &= (m - 1);
        const uint64_t th = tables[slot].handle;
        if ((th & 0xF000000000000000ull) == 0xF000000000000000ull)
            continue;
        const bool in0 = (end[0] > beg[0]) && (th >= beg[0] && th < end[0]);
        const bool in1 = (end[1] > beg[1]) && (th >= beg[1] && th < end[1]);
        if (!in0 && !in1)
            filtered &= ~(1ull << slot);
    }
    return filtered;
}

void RestoreD3D12State(command_list *cmd, const CmdTrack &tr,
                       bool restore_rtvs = true, const D3D12HeapSnapshot *heap_snap = nullptr) {
    auto *raw_cl = cmd ? reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native()) : nullptr;
    device *dev = cmd ? cmd->get_device() : nullptr;

    descriptor_table heap_tables[2] = {};
    uint32_t heap_cnt = 0;
    if (tr.last_view_table.handle)    heap_tables[heap_cnt++] = tr.last_view_table;
    if (tr.last_sampler_table.handle) heap_tables[heap_cnt++] = tr.last_sampler_table;
    RestoreD3D12DescriptorHeaps(cmd, heap_snap, heap_tables, heap_cnt);

    if (tr.gfx_root_layout.handle) {
        // Compute dispatch never modifies D3D12's graphics root signature; skip redundant
        // SetGraphicsRootSignature rebind when safe_gfx_mask == 0 so untracked graphics root
        // bindings remain intact.
        const uint64_t safe_gfx_mask = FilterTableMaskForActiveHeaps(dev, tr.gfx_table_mask, tr.gfx_tables, heap_snap);
        if (safe_gfx_mask != 0)
            ReplayTrackedTableRuns(cmd, shader_stage::all_graphics, tr.gfx_root_layout, safe_gfx_mask, tr.gfx_tables);
        ReplayTrackedConstants(cmd, shader_stage::all_graphics, tr.gfx_root_layout, tr.gfx_consts, tr.gfx_const_count);
        ReplayTrackedRootDescs(cmd, raw_cl, shader_stage::all_graphics, tr.gfx_root_layout,
                               tr.gfx_root_descs, tr.gfx_root_desc_count);
    }

    if (tr.comp_root_layout.handle) {
        const uint64_t safe_comp_mask = FilterTableMaskForActiveHeaps(dev, tr.comp_table_mask, tr.comp_tables, heap_snap);
        if (safe_comp_mask != 0)
            ReplayTrackedTableRuns(cmd, shader_stage::all_compute, tr.comp_root_layout, safe_comp_mask, tr.comp_tables);
        else
            cmd->bind_descriptor_tables(shader_stage::all_compute, tr.comp_root_layout, 0, 0, nullptr);
        ReplayTrackedConstants(cmd, shader_stage::all_compute, tr.comp_root_layout, tr.comp_consts, tr.comp_const_count);
        ReplayTrackedRootDescs(cmd, raw_cl, shader_stage::all_compute, tr.comp_root_layout,
                               tr.comp_root_descs, tr.comp_root_desc_count);
    }

    if (tr.last_bound_stage == pipeline_stage::all_compute && tr.comp_pipeline.handle)
        cmd->bind_pipeline(pipeline_stage::all_compute, tr.comp_pipeline);
    else if (tr.last_bound_stage == pipeline_stage::all_ray_tracing && tr.rt_pipeline.handle)
        cmd->bind_pipeline(pipeline_stage::all_ray_tracing, tr.rt_pipeline);
    else if (tr.gfx_pipeline.handle)
        cmd->bind_pipeline(pipeline_stage::all_graphics, tr.gfx_pipeline);

    if (restore_rtvs && (tr.curr_rtv_count > 0 || tr.curr_dsv.handle)) {
        uint32_t safe_rtv_count = tr.curr_rtv_count;
        while (safe_rtv_count > 0 && tr.curr_rtvs[safe_rtv_count - 1].handle == 0)
            --safe_rtv_count;
        if (safe_rtv_count > 0 || tr.curr_dsv.handle) {
            cmd->bind_render_targets_and_depth_stencil(safe_rtv_count,
                                                       safe_rtv_count > 0 ? tr.curr_rtvs.data() : nullptr,
                                                       tr.curr_dsv);
        }
    }
}

struct D3D11CSBackup {
    ID3D11DeviceContext       *ctx = nullptr;
    ID3D11ComputeShader       *cs  = nullptr;
    ID3D11Buffer              *cb0 = nullptr;
    ID3D11ShaderResourceView  *srvs[8]{};
    ID3D11UnorderedAccessView *uavs[8]{};
    ID3D11SamplerState        *smps[2]{};
    ID3D11RenderTargetView    *om_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView    *om_dsv = nullptr;
    ID3D11UnorderedAccessView *om_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
    bool                       had_om_bindings = false;

    ~D3D11CSBackup() {
        ReleaseAll();
    }

    void ReleaseAll() {
        if (cs)     { cs->Release();     cs = nullptr; }
        if (cb0)    { cb0->Release();    cb0 = nullptr; }
        if (om_dsv) { om_dsv->Release(); om_dsv = nullptr; }
        for (auto *&p : srvs)    { if (p) { p->Release(); p = nullptr; } }
        for (auto *&p : uavs)    { if (p) { p->Release(); p = nullptr; } }
        for (auto *&p : smps)    { if (p) { p->Release(); p = nullptr; } }
        for (auto *&p : om_rtvs) { if (p) { p->Release(); p = nullptr; } }
        for (auto *&p : om_uavs) { if (p) { p->Release(); p = nullptr; } }
    }

    void Save(command_list *cmd) {
        ReleaseAll();
        had_om_bindings = false;
        ctx = cmd ? reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native()) : nullptr;
        if (!ctx) return;
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(0, 1, &cb0);
        ctx->CSGetShaderResources(0, 8, srvs);
        ctx->CSGetUnorderedAccessViews(0, 8, uavs);
        ctx->CSGetSamplers(0, 2, smps);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, om_rtvs, &om_dsv);
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, om_uavs);
        had_om_bindings = (om_dsv != nullptr);
        for (auto *p : om_rtvs) {
            if (p) { had_om_bindings = true; break; }
        }
        if (!had_om_bindings) {
            for (auto *p : om_uavs) {
                if (p) { had_om_bindings = true; break; }
            }
        }
        // Unbind OM RTVs/DSV/PS UAVs before CS dispatch so binding a swapchain backbuffer
        // directly as CS SRV t0 never triggers D3D11's hazard-resolution NULL black screen.
        if (had_om_bindings)
            ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 0, nullptr, nullptr);
    }

    static void UnbindAllCS(ID3D11DeviceContext *c) {
        if (!c) return;
        ID3D11ShaderResourceView *null_srv[8]{};
        ID3D11UnorderedAccessView *null_uav[8]{};
        c->CSSetShaderResources(0, 8, null_srv);
        c->CSSetUnorderedAccessViews(0, 8, null_uav, nullptr);
    }

    void Restore() {
        if (!ctx) {
            ReleaseAll();
            return;
        }
        UnbindAllCS(ctx);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb0);
        ctx->CSSetShaderResources(0, 8, srvs);
        ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
        ctx->CSSetSamplers(0, 2, smps);
        if (had_om_bindings) {
            UINT rtv_count = 0;
            for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (om_rtvs[i] != nullptr)
                    rtv_count = i + 1u;
            }
            UINT uav_first = D3D11_PS_CS_UAV_REGISTER_COUNT;
            UINT uav_last = 0;
            bool any_om_uav = false;
            for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
                if (om_uavs[i] != nullptr) {
                    if (!any_om_uav) uav_first = i;
                    uav_last = i;
                    any_om_uav = true;
                }
            }
            if (any_om_uav) {
                const UINT uav_start = (std::max)(rtv_count, uav_first);
                if (uav_start <= uav_last) {
                    const UINT uav_count = (uav_last - uav_start) + 1u;
                    static constexpr UINT kKeepCounts[D3D11_PS_CS_UAV_REGISTER_COUNT] = {
                        ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u
                    };
                    ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                        rtv_count, rtv_count > 0 ? om_rtvs : nullptr, om_dsv,
                        uav_start, uav_count, &om_uavs[uav_start], kKeepCounts);
                } else {
                    ctx->OMSetRenderTargets(rtv_count, rtv_count > 0 ? om_rtvs : nullptr, om_dsv);
                }
            } else {
                ctx->OMSetRenderTargets(rtv_count, rtv_count > 0 ? om_rtvs : nullptr, om_dsv);
            }
            had_om_bindings = false;
        }
        ReleaseAll();
        ctx = nullptr;
    }
};

// ============================================================================
// 6. Core Pre-FG / Standard Dispatch Execution
// ============================================================================

AddonCB BuildAddonCB(uint32_t w, uint32_t h, format fmt, const AddonConfig &cfg, int eff_mode,
                     uint32_t clock_tenth_ms, uint32_t settings_flags = 0u) {
    (void)fmt;
    return fo32_runtime::BuildEotfAddonCB(w, h, cfg, cfg.boost_roll_off, eff_mode, clock_tenth_ms,
                                          203.0f, 1, 0u, 0u, settings_flags);
}

void DispatchStage(command_list *cmd, const StageGpu &st, const AddonCB &cb,
                   const resource_view *srvs, uint32_t srv_count,
                   const resource_view *uavs, uint32_t uav_count,
                   const sampler *smps,
                   uint32_t dx, uint32_t dy, uint32_t dz,
                   bool is_d3d11, ID3D11DeviceContext *d3d11_ctx) {
    if (is_d3d11 && d3d11_ctx)
        D3D11CSBackup::UnbindAllCS(d3d11_ctx);

    cmd->bind_pipeline(pipeline_stage::all_compute, st.pipe);
    cmd->push_constants(shader_stage::compute, st.layout, 0, 0,
                        static_cast<uint32_t>(sizeof(AddonCB) / sizeof(uint32_t)), &cb);

    if (srv_count > 0) {
        descriptor_table_update u_srv = {};
        u_srv.binding = 0; u_srv.count = srv_count;
        u_srv.type = descriptor_type::texture_shader_resource_view;
        u_srv.descriptors = srvs;
        cmd->push_descriptors(shader_stage::compute, st.layout, 1, u_srv);
    }

    if (uav_count > 0) {
        descriptor_table_update u_uav = {};
        u_uav.binding = 0; u_uav.count = uav_count;
        u_uav.type = descriptor_type::texture_unordered_access_view;
        u_uav.descriptors = uavs;
        cmd->push_descriptors(shader_stage::compute, st.layout, 2, u_uav);
    }

    descriptor_table_update u_smp = {};
    u_smp.binding = 0; u_smp.count = 2;
    u_smp.type = descriptor_type::sampler;
    u_smp.descriptors = smps;
    cmd->push_descriptors(shader_stage::compute, st.layout, 3, u_smp);

    cmd->dispatch(dx, dy, dz);
}

inline StageGpu SelectHlHStageLocked(const AddonCB &cb) {
    if (g_gpu.is_d3d12) {
        if (cb.EffectiveInputMode == 1 && g_gpu.pipe_hl_h_pq.handle)
            return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_pq };
        if (cb.EffectiveInputMode == 0 && g_gpu.pipe_hl_h_scrgb.handle)
            return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_scrgb };
    }
    return g_gpu.st_hl_h;
}

inline StageGpu SelectMainStageLocked(const AddonCB &cb) {
    if (g_gpu.is_d3d12 && cb.ShowOSD == 0u && cb.EnableSplitScreenCompare == 0u &&
        (cb.EnableNearBlackLift == 0u || cb.NearBlackLiftNits <= 1e-6f)) {
        if (cb.EffectiveInputMode == 1 && g_gpu.pipe_main_pq_clean.handle)
            return { g_gpu.st_main.layout, g_gpu.pipe_main_pq_clean };
        if (cb.EffectiveInputMode == 0 && g_gpu.pipe_main_scrgb_clean.handle)
            return { g_gpu.st_main.layout, g_gpu.pipe_main_scrgb_clean };
    }
    return g_gpu.st_main;
}

inline StageGpu SelectMainInPlaceStageLocked(const AddonCB &cb) {
    if (g_gpu.is_d3d12 && cb.ShowOSD == 0u && cb.EnableSplitScreenCompare == 0u &&
        (cb.EnableNearBlackLift == 0u || cb.NearBlackLiftNits <= 1e-6f)) {
        const bool fast_ok = (cb.BoostMode == 0u || cb.HighlightContrastStrength <= 0.01f || cb.BoostRollOff <= 0.0f);
        if (cb.EffectiveInputMode == 1) {
            const pipeline p = fast_ok ? g_gpu.pipe_main_ip_pq_fast : g_gpu.pipe_main_ip_pq_full;
            if (p.handle) return { g_gpu.st_main_inplace.layout, p };
        } else if (cb.EffectiveInputMode == 0) {
            const pipeline p = fast_ok ? g_gpu.pipe_main_ip_scrgb_fast : g_gpu.pipe_main_ip_scrgb_full;
            if (p.handle) return { g_gpu.st_main_inplace.layout, p };
        }
    }
    return g_gpu.st_main_inplace;
}

// Execute Pre-FG or Standard compute pipeline on `target_res`.
// - On normal frames, binds `target_res` directly via a cached SRV (zero 4K pre-copy).
// - When clean screenshot capture is armed (`need_clean_shot_copy`) or target cannot bind as SRV,
//   copies untouched `target_res -> io.src[slot]` first so Before/After screenshots stay untouched.
bool RunBoostOnTarget(command_list *cmd, resource target_res, resource_usage target_state,
                      bool is_immediate, command_queue *imm_queue, bool capture_only,
                      const std::vector<DerivedReplayTarget> *hudless_replays = nullptr,
                      HudlessReplayStats *out_hl_stats = nullptr,
                      bool force_clean_copy = false) {
    if (!cmd || !target_res.handle) return false;
    ScopedAddonDispatch dispatch_guard;
    device *dev = cmd->get_device();
    if (!dev) return false;

    const resource_desc tdesc = dev->get_resource_desc(target_res);
    if (tdesc.type != resource_type::texture_2d || tdesc.texture.samples > 1 ||
        !IsSwapchainHdrFormat(tdesc.texture.format))
        return false;

    bool is_swapchain_bb = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        is_swapchain_bb = (g_swapchain_backbuffers.find(target_res.handle) != g_swapchain_backbuffers.end());
    }

    AddonConfig cfg_snap;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        cfg_snap = g_cfg;
    }

    const int eff_mode = ResolveEffectiveInputMode(tdesc.texture.format, cfg_snap.hdr_input_mode);
    g_gpu.last_effective_mode.store(eff_mode, std::memory_order_release);

    const bool any_work = fo32_runtime::ComputeEotfNeed(cfg_snap);
    const bool will_run_compute = !capture_only && any_work && (eff_mode < 2 || cfg_snap.show_osd);
    if (!capture_only && !will_run_compute)
        return false;

    std::lock_guard<std::mutex> glock(g_gpu.mutex);
    if (!EnsurePipelinesLocked(dev) ||
        !EnsurePersistentTexturesLocked(dev) ||
        !EnsureResolutionTexturesLocked(dev, tdesc.texture.width, tdesc.texture.height, tdesc.texture.format))
        return false;

    const bool is_d3d12 = IsD3D12Device(dev);
    if (is_immediate) {
        g_gpu.last_imm_src_slot = -1;
        g_gpu.last_imm_ts_slot = -1;
        g_gpu.last_imm_gpu_write = false;
        if (imm_queue && is_d3d12 && !IsForeignWriterIdleForImmediateLocked(dev, imm_queue))
            return false;
    } else if (!capture_only && is_d3d12) {
        if (!IsForeignWriterIdleForWorkerLocked(dev))
            return false;
    }

    const bool need_clean_shot_copy =
        cfg_snap.exclude_from_screenshots && (capture_only || force_clean_copy);

    const resource_view direct_srv = (!need_clean_shot_copy)
        ? GetOrCreateTargetSrvLocked(dev, target_res, tdesc, is_swapchain_bb)
        : resource_view{ 0 };
    const bool use_direct_target_srv = (direct_srv.handle != 0);

    const bool is_d3d11 = !is_d3d12;
    CmdTrack *tr = (!is_immediate && !is_d3d11) ? FindCmdTrack(cmd) : nullptr;
    const D3D12HeapSnapshot d3d12_heap_snap = (will_run_compute && !is_immediate && !is_d3d11)
        ? SnapshotD3D12DescriptorHeaps(cmd,
                                       tr ? tr->gfx_root_layout.handle : 0ull,
                                       tr ? tr->comp_root_layout.handle : 0ull)
        : D3D12HeapSnapshot{};
    D3D11CSBackup d3d11_save;
    bool d3d11_saved = false;
    if (will_run_compute && is_d3d11) {
        d3d11_save.Save(cmd);
        d3d11_saved = true;
    }

    const auto slot_reader_busy = [&](int s) -> bool {
        return is_d3d12 && g_gpu.io.slot_reader_val[s] != 0 &&
               !IsQueueFenceCompletedLocked(dev, g_gpu.io.slot_reader_token[s], g_gpu.io.slot_reader_val[s]);
    };

    int captured_src_slot = -1;
    resource_view active_src_srv = direct_srv;
    if (!use_direct_target_srv) {
        int slot = g_gpu.io.next_capture_slot & 1;
        if (slot_reader_busy(slot)) {
            const int alt = slot ^ 1;
            if (!slot_reader_busy(alt))
                slot = alt;
            else {
                if (d3d11_saved) d3d11_save.Restore();
                return false;
            }
        }
        g_gpu.io.next_capture_slot = slot ^ 1;
        g_gpu.io.slot_reader_token[slot] = 0;
        g_gpu.io.slot_reader_val[slot]   = 0;
        g_gpu.io.slot_needs_post_signal[slot] = false;
        Tex2D &src_tex = g_gpu.io.src[slot];

        // Capture untouched native frame into io.src[slot] BEFORE any boost runs
        const resource bar_res[2] = { target_res, src_tex.res };
        const resource_usage old_st[2] = { target_state, resource_usage::shader_resource };
        const resource_usage new_st[2] = { resource_usage::copy_source, resource_usage::copy_dest };
        EmitD3D12Barriers(cmd, 2, bar_res, old_st, new_st);
        cmd->copy_resource(target_res, src_tex.res);
        const resource_usage post_st[2] = { target_state, resource_usage::shader_resource };
        EmitD3D12Barriers(cmd, 2, bar_res, new_st, post_st);

        active_src_srv = src_tex.srv;
        captured_src_slot = slot;
        if (tr) {
            tr->pending_src_slot = slot;
            tr->pending_gpu_write = true;
        } else if (is_immediate && imm_queue) {
            g_gpu.io.last_captured_slot = slot;
            g_gpu.io.slot_valid[slot] = true;
            g_gpu.io.slot_fence_token[slot] = 0;
            g_gpu.io.slot_fence_val[slot] = 0;
            g_gpu.io.slot_needs_post_signal[slot] = false;
            g_gpu.last_imm_src_slot = slot;
            g_gpu.last_imm_gpu_write = true;
        }
    } else if (!g_shot_ctrl.IsCaptureActive()) {
        // Normal zero-copy frame: do not expose stale io.src buffers from an older scene
        g_gpu.io.slot_valid[0] = false;
        g_gpu.io.slot_valid[1] = false;
        g_gpu.io.slot_needs_post_signal[0] = false;
        g_gpu.io.slot_needs_post_signal[1] = false;
        g_gpu.io.last_captured_slot = -1;
        UpdateAnyPostSubmitPendingLocked();
    }

    Tex2D &out_tex = g_gpu.io.out_boost;
    bool touched_compute_state = false;

    if (will_run_compute && active_src_srv.handle) {
        touched_compute_state = true;
        if (tr)
            tr->pending_gpu_write = true;
        else if (is_immediate)
            g_gpu.last_imm_gpu_write = true;
        g_gpu.boost_count_win.fetch_add(1, std::memory_order_relaxed);

        int ts_slot = -1;
        if (g_gpu.ts_heap.handle && g_gpu.ts_readback.handle && (!tr || tr->pending_ts_slot < 0)) {
            for (uint32_t probe = 0; probe < GpuState::kTsSlots; ++probe) {
                const uint32_t cand_ts = (g_gpu.ts_next_slot + probe) % GpuState::kTsSlots;
                if (!g_gpu.ts_in_flight[cand_ts]) {
                    ts_slot = static_cast<int>(cand_ts);
                    g_gpu.ts_next_slot = (cand_ts + 1u) % GpuState::kTsSlots;
                    cmd->end_query(g_gpu.ts_heap, query_type::timestamp, static_cast<uint32_t>(ts_slot * 2));
                    break;
                }
            }
        }

        if (use_direct_target_srv)
            EmitD3D12Barrier(cmd, target_res, target_state, resource_usage::shader_resource);

        const uint64_t cur_settings_gen = g_eotf_settings_gen.load(std::memory_order_acquire);
        const uint32_t cb_settings_flags =
            (g_gpu.last_applied_eotf_settings_gen != cur_settings_gen)
                ? fo32_runtime::kCbFlagInstantSettingsSnap
                : 0u;
        g_gpu.last_applied_eotf_settings_gen = cur_settings_gen;
        const uint32_t clock_tenth_ms = fo32_runtime::GetMeasurementClockTenthMs();
        const AddonCB cb = BuildAddonCB(tdesc.texture.width, tdesc.texture.height,
                                        tdesc.texture.format, cfg_snap, eff_mode, clock_tenth_ms, cb_settings_flags);
        const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };

        // --- Pass 1: CS_SetupAndClear ---
        {
            const resource bar_srv[2] = { g_gpu.tex_apl_instant.res, g_gpu.tex_apl.res };
            const resource_usage u_uav[2] = { resource_usage::unordered_access, resource_usage::unordered_access };
            const resource_usage u_srv[2] = { resource_usage::shader_resource, resource_usage::shader_resource };
            EmitD3D12Barriers(cmd, 2, bar_srv, u_uav, u_srv);

            const resource_view srvs[2] = { g_gpu.tex_apl_instant.srv, g_gpu.tex_apl.srv };
            const resource_view uavs[7] = {
                g_gpu.tex_apl_clock.uav,
                g_gpu.tex_apl_prev.uav,
                g_gpu.tex_fast_pq_nits.uav,
                g_gpu.tex_row_hist_count.uav,
                g_gpu.tex_row_hist_offset10.uav,
                g_gpu.tex_row_hist_max_nits.uav,
                g_gpu.tex_row_meta.uav
            };
            DispatchStage(cmd, g_gpu.st_setup, cb, srvs, 2, uavs, 7, smps, 1, 1, 1, is_d3d11, d3d11_save.ctx);

            EmitD3D12Barriers(cmd, 2, bar_srv, u_srv, u_uav);
        }

        // --- Pass 2: CS_BuildRowHistogram ---
        {
            const resource bar_srv[2] = { g_gpu.tex_apl_prev.res, g_gpu.tex_fast_pq_nits.res };
            const resource_usage u_uav[2] = { resource_usage::unordered_access, resource_usage::unordered_access };
            const resource_usage u_srv[2] = { resource_usage::shader_resource, resource_usage::shader_resource };
            EmitD3D12Barriers(cmd, 2, bar_srv, u_uav, u_srv);

            const resource bar_rw[4] = {
                g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res
            };
            const resource_usage u_uav4[4] = {
                resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access
            };
            EmitD3D12Barriers(cmd, 4, bar_rw, u_uav4, u_uav4);

            const resource_view srvs[3] = { active_src_srv, g_gpu.tex_apl_prev.srv, g_gpu.tex_fast_pq_nits.srv };
            const resource_view uavs[4] = {
                g_gpu.tex_row_hist_count.uav, g_gpu.tex_row_hist_offset10.uav,
                g_gpu.tex_row_hist_max_nits.uav, g_gpu.tex_row_meta.uav
            };
            DispatchStage(cmd, g_gpu.st_build, cb, srvs, 3, uavs, 4, smps,
                          cb.TileCountX, cb.RollingRowSlots, 1, is_d3d11, d3d11_save.ctx);

            EmitD3D12Barriers(cmd, 2, bar_srv, u_srv, u_uav);
        }

        // --- Pass 3: CS_SolveSmoothAndBuildLUT (2 groups: APL/LUT + neural pan motion) ---
        {
            const resource bar_srv[7] = {
                g_gpu.tex_apl_prev.res, g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res, g_gpu.tex_apl_clock.res,
                g_gpu.tex_fast_pq_nits.res
            };
            const resource_usage u_uav[7] = {
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access
            };
            const resource_usage u_srv[7] = {
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource
            };
            EmitD3D12Barriers(cmd, 7, bar_srv, u_uav, u_srv);

            const resource_view srvs[8] = {
                active_src_srv, g_gpu.tex_apl_prev.srv, g_gpu.tex_row_hist_count.srv,
                g_gpu.tex_row_hist_offset10.srv, g_gpu.tex_row_hist_max_nits.srv,
                g_gpu.tex_row_meta.srv, g_gpu.tex_apl_clock.srv,
                g_gpu.tex_fast_pq_nits.srv // 1-channel R32_FLOAT dummy t7 (Pre-UI HUD delta is WuWa-only)
            };
            const resource_view uavs[8] = {
                g_gpu.tex_apl.uav, g_gpu.tex_boost_params.uav, g_gpu.tex_apl_instant.uav,
                g_gpu.tex_pq_frame_nits.uav, g_gpu.tex_pq_frame_boost.uav,
                g_gpu.tex_neural_prev.uav, g_gpu.tex_neural_clock.uav, g_gpu.tex_neural_state.uav
            };
            DispatchStage(cmd, g_gpu.st_solve, cb, srvs, 8, uavs, 8, smps, 2, 1, 1, is_d3d11, d3d11_save.ctx);

            // Restore Pass-3 SRVs back to UAV AND emit explicit inter-frame UAV barriers on persistent
            // neural motion textures (`tex_neural_prev`, `tex_neural_clock`) that stay in UAV across frames.
            const resource bar_post_solve[9] = {
                g_gpu.tex_apl_prev.res, g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res, g_gpu.tex_apl_clock.res,
                g_gpu.tex_fast_pq_nits.res,
                g_gpu.tex_neural_prev.res, g_gpu.tex_neural_clock.res
            };
            const resource_usage post_solve_old[9] = {
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource,
                resource_usage::unordered_access, resource_usage::unordered_access
            };
            const resource_usage post_solve_new[9] = {
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access
            };
            EmitD3D12Barriers(cmd, 9, bar_post_solve, post_solve_old, post_solve_new);
        }

        // Prepare SRVs needed by HL passes & CS_MainBoost
        {
            const bool run_main_bilateral = (cfg_snap.boost_mode != 0 && cfg_snap.enable_eotf_boost &&
                                             cfg_snap.highlight_contrast_strength > 0.01f && cfg_snap.boost_roll_off > 0.0f);
            const resource bar_main[7] = {
                g_gpu.tex_apl.res, g_gpu.tex_boost_params.res, g_gpu.tex_apl_instant.res,
                g_gpu.tex_pq_frame_nits.res, g_gpu.tex_pq_frame_boost.res, g_gpu.tex_neural_state.res,
                g_gpu.tex_hlpq_a.res
            };
            const resource_usage u_uav[7] = {
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access
            };
            const resource_usage u_srv[7] = {
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource,
                resource_usage::shader_resource
            };
            EmitD3D12Barriers(cmd, run_main_bilateral ? 6u : 7u, bar_main, u_uav, u_srv);

            // --- Passes 4 & 5: Optional Highlight Bilateral Contrast (Full mode only!) ---
            if (run_main_bilateral) {
                const resource_view srvs_h[3] = { active_src_srv, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv };
                const resource_view uavs_h[1] = { g_gpu.tex_hlpq_b.uav };
                DispatchStage(cmd, SelectHlHStageLocked(cb), cb, srvs_h, 3, uavs_h, 1, smps,
                              (cb.HalfWidth + 31u) / 32u, (cb.HalfHeight + 3u) / 4u, 1, is_d3d11, d3d11_save.ctx);

                EmitD3D12Barrier(cmd, g_gpu.tex_hlpq_b.res, resource_usage::unordered_access, resource_usage::shader_resource);
                const resource_view srvs_v[2] = { g_gpu.tex_hlpq_b.srv, g_gpu.tex_boost_params.srv };
                const resource_view uavs_v[1] = { g_gpu.tex_hlpq_a.uav };
                DispatchStage(cmd, g_gpu.st_hl_v, cb, srvs_v, 2, uavs_v, 1, smps,
                              (cb.HalfWidth + 15u) / 16u, (cb.HalfHeight + 127u) / 128u, 1, is_d3d11, d3d11_save.ctx);
                EmitD3D12BarrierPair(cmd,
                    g_gpu.tex_hlpq_b.res, resource_usage::shader_resource, resource_usage::unordered_access,
                    g_gpu.tex_hlpq_a.res, resource_usage::unordered_access, resource_usage::shader_resource);
            }

            // --- Pass 6: CS_MainBoostInPlace (D3D12 zero-copy UAV when sharpen off) or CS_MainBoost + copy ---
            const resource_view direct_uav = (!is_d3d11 && use_direct_target_srv && !need_clean_shot_copy &&
                                              !cfg_snap.enable_neural_sharpen && g_gpu.st_main_inplace.pipe.handle != 0)
                ? GetOrCreateTargetUavLocked(dev, target_res, tdesc, is_swapchain_bb)
                : resource_view{ 0 };
            if (out_hl_stats)
                out_hl_stats->main_used_uav = (direct_uav.handle != 0);
            if (direct_uav.handle != 0) {
                EmitD3D12Barrier(cmd, target_res, resource_usage::shader_resource, resource_usage::unordered_access);
                const resource_view srvs_ip[7] = {
                    g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                    g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                    g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                };
                const resource_view uavs_ip[1] = { direct_uav };
                DispatchStage(cmd, SelectMainInPlaceStageLocked(cb), cb, srvs_ip, 7, uavs_ip, 1, smps,
                              (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1, false, nullptr);

                EmitD3D12Barrier(cmd, target_res, resource_usage::unordered_access, target_state);
            } else {
                const resource_view srvs_m[8] = {
                    active_src_srv, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                    g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                    g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                };
                const resource_view uavs_m[1] = { out_tex.uav };
                DispatchStage(cmd, SelectMainStageLocked(cb), cb, srvs_m, 8, uavs_m, 1, smps,
                              (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1, is_d3d11, d3d11_save.ctx);

                if (is_d3d11 && d3d11_save.ctx)
                    D3D11CSBackup::UnbindAllCS(d3d11_save.ctx);

                // Copy out_tex -> target_res and restore target_res back to target_state
                const resource copy_res[2] = { out_tex.res, target_res };
                const resource_usage target_cur_st = use_direct_target_srv ? resource_usage::shader_resource : target_state;
                const resource_usage copy_old[2] = { resource_usage::unordered_access, target_cur_st };
                const resource_usage copy_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
                EmitD3D12Barriers(cmd, 2, copy_res, copy_old, copy_mid);
                cmd->copy_resource(out_tex.res, target_res);
                const resource_usage copy_done[2] = { resource_usage::unordered_access, target_state };
                EmitD3D12Barriers(cmd, 2, copy_res, copy_mid, copy_done);
            }

            // Multi-handoff DLSS-G consistency: replay Pass 6 using the exact solved frame LUT onto
            // Streamline's pre-UI HUDLess leaf copies (rebuilding half-res bilateral base ONCE per unique
            // pre-UI snapshot, ordering UAV-capable primaries first, batching barriers, and DMA-copying
            // boosted output to pixel-identical sibling leaves).
            if (hudless_replays && !hudless_replays->empty() && !is_d3d11) {
                struct PreparedHlTarget {
                    DerivedReplayTarget ht{};
                    format              norm_fmt = format::unknown;
                    uint32_t            usage = 0;
                    int                 h_mode = 0;
                    resource_view       srv{ 0 };
                    resource_view       uav{ 0 };
                };
                PreparedHlTarget prepared[8];
                size_t prep_count = 0;
                const bool allow_hl_uav = (!cfg_snap.enable_neural_sharpen && g_gpu.st_main_inplace.pipe.handle != 0);
                for (const auto &ht : *hudless_replays) {
                    if (prep_count >= 8u || !ht.res.handle || ht.res.handle == target_res.handle)
                        continue;
                    const resource_desc hdesc = dev->get_resource_desc(ht.res);
                    if (hdesc.type != resource_type::texture_2d ||
                        hdesc.texture.width != tdesc.texture.width ||
                        hdesc.texture.height != tdesc.texture.height ||
                        !IsSwapchainHdrFormat(hdesc.texture.format))
                        continue;
                    const format h_norm_fmt = NormalizeColorViewFormat(hdesc.texture.format);
                    const int h_mode = ResolveEffectiveInputMode(hdesc.texture.format, cfg_snap.hdr_input_mode);
                    if (h_mode != 0 && h_mode != 1)
                        continue;
                    if (h_mode != eff_mode)
                        continue; // Match solved frame LUT transfer function (never sample unbuilt PQ LUTs from scRGB main pass)
                    PreparedHlTarget &pe = prepared[prep_count++];
                    pe.ht = ht;
                    pe.norm_fmt = h_norm_fmt;
                    pe.usage = static_cast<uint32_t>(hdesc.usage);
                    pe.h_mode = h_mode;
                    pe.srv = GetOrCreateTargetSrvLocked(dev, ht.res, hdesc, false);
                    pe.uav = allow_hl_uav ? GetOrCreateTargetUavLocked(dev, ht.res, hdesc, false) : resource_view{ 0 };
                }

                if (prep_count > 1u) {
                    std::stable_sort(prepared, prepared + prep_count,
                        [](const PreparedHlTarget &a, const PreparedHlTarget &b) {
                            if (a.ht.snapshot_key != b.ht.snapshot_key)
                                return a.ht.snapshot_key < b.ht.snapshot_key;
                            if (a.norm_fmt != b.norm_fmt)
                                return static_cast<uint32_t>(a.norm_fmt) < static_cast<uint32_t>(b.norm_fmt);
                            if (a.ht.full_copy != b.ht.full_copy)
                                return a.ht.full_copy && !b.ht.full_copy;
                            const bool a_uav = (a.uav.handle != 0);
                            const bool b_uav = (b.uav.handle != 0);
                            if (a_uav != b_uav)
                                return a_uav && !b_uav;
                            const bool a_srv = (a.srv.handle != 0);
                            const bool b_srv = (b.srv.handle != 0);
                            return a_srv && !b_srv;
                        });
                }

                const bool need_hl_bilateral = run_main_bilateral;
                uint64_t hl_bilateral_snap_key = 0;
                uint64_t cached_hl_snap_key = 0;
                format   cached_hl_norm_fmt = format::unknown;
                resource cached_hl_src{ 0 };
                resource_usage cached_hl_orig_state = resource_usage::undefined;
                bool     cached_hl_in_copy_source = false;
                bool     out_tex_in_copy_source = false;

                auto flush_held_copy_sources = [&]() {
                    if (out_tex_in_copy_source) {
                        EmitSafeBarrier(cmd, out_tex.res, resource_usage::copy_source, resource_usage::unordered_access);
                        out_tex_in_copy_source = false;
                    }
                    if (cached_hl_in_copy_source) {
                        EmitSafeBarrier(cmd, cached_hl_src, resource_usage::copy_source, cached_hl_orig_state);
                        cached_hl_in_copy_source = false;
                    }
                };

                auto record_leaf_diag = [&](const PreparedHlTarget &pe_d, uint8_t path_code) {
                    if (!out_hl_stats || out_hl_stats->leaf_count >= 8u)
                        return;
                    HudlessLeafDiag &ld = out_hl_stats->leaves[out_hl_stats->leaf_count++];
                    ld.res = pe_d.ht.res.handle;
                    ld.snap = pe_d.ht.snapshot_key;
                    ld.fmt = static_cast<uint32_t>(pe_d.norm_fmt);
                    ld.usage = pe_d.usage;
                    ld.state = static_cast<uint32_t>(pe_d.ht.state);
                    ld.first_state = static_cast<uint32_t>(pe_d.ht.first_barrier_state);
                    ld.barriers = pe_d.ht.barrier_count;
                    ld.full_copy = pe_d.ht.full_copy ? 1u : 0u;
                    ld.uav_cap = (pe_d.uav.handle != 0) ? 1u : 0u;
                    ld.srv_cap = (pe_d.srv.handle != 0) ? 1u : 0u;
                    ld.path = path_code;
                };

                // Pick an idle io.src scratch slot that NEVER clobbers the Post-UI clean screenshot slot
                // captured for this frame (`captured_src_slot` / `tr->pending_src_slot`) or an in-flight reader.
                int hl_scratch_slot = -1;
                if (captured_src_slot >= 0) {
                    const int cand = captured_src_slot ^ 1;
                    if (!slot_reader_busy(cand))
                        hl_scratch_slot = cand;
                } else if (!slot_reader_busy(0)) {
                    hl_scratch_slot = 0;
                } else if (!slot_reader_busy(1)) {
                    hl_scratch_slot = 1;
                }

                for (size_t idx = 0; idx < prep_count; ++idx) {
                    const PreparedHlTarget &pe = prepared[idx];
                    const DerivedReplayTarget &ht = pe.ht;
                    const format h_norm_fmt = pe.norm_fmt;
                    const bool has_next_matching_sibling =
                        (idx + 1u < prep_count && ht.full_copy && ht.snapshot_key != 0 &&
                         prepared[idx + 1u].ht.full_copy &&
                         prepared[idx + 1u].ht.snapshot_key == ht.snapshot_key &&
                         prepared[idx + 1u].norm_fmt == h_norm_fmt);

                    // Fast-path: pixel-identical full-copy sibling leaf from the exact same unmodified
                    // pre-UI snapshot -> hardware CopyResource instead of rerunning bilateral + MainBoost.
                    if (ht.full_copy && ht.snapshot_key != 0 &&
                        ht.snapshot_key == cached_hl_snap_key && h_norm_fmt == cached_hl_norm_fmt) {
                        if (out_tex_in_copy_source && out_tex.res.handle != 0) {
                            EmitSafeBarrier(cmd, ht.res, ht.state, resource_usage::copy_dest);
                            cmd->copy_resource(out_tex.res, ht.res);
                            if (!has_next_matching_sibling) {
                                EmitSafeBarrierPair(cmd,
                                    out_tex.res, resource_usage::copy_source, resource_usage::unordered_access,
                                    ht.res, resource_usage::copy_dest, ht.state);
                                out_tex_in_copy_source = false;
                            } else {
                                EmitSafeBarrier(cmd, ht.res, resource_usage::copy_dest, ht.state);
                            }
                            if (out_hl_stats) out_hl_stats->dma_copies++;
                            record_leaf_diag(pe, 4u);
                            continue;
                        }
                        if (cached_hl_in_copy_source && cached_hl_src.handle != 0 && cached_hl_src.handle != ht.res.handle) {
                            EmitSafeBarrier(cmd, ht.res, ht.state, resource_usage::copy_dest);
                            cmd->copy_resource(cached_hl_src, ht.res);
                            if (!has_next_matching_sibling) {
                                EmitSafeBarrierPair(cmd,
                                    cached_hl_src, resource_usage::copy_source, cached_hl_orig_state,
                                    ht.res, resource_usage::copy_dest, ht.state);
                                cached_hl_in_copy_source = false;
                            } else {
                                EmitSafeBarrier(cmd, ht.res, resource_usage::copy_dest, ht.state);
                            }
                            if (out_hl_stats) out_hl_stats->dma_copies++;
                            record_leaf_diag(pe, 4u);
                            continue;
                        }
                    }

                    flush_held_copy_sources();

                    AddonCB cb_h = cb;
                    cb_h.EffectiveInputMode = pe.h_mode;
                    cb_h.ShowOSD = 0u;

                    resource_usage cur_h_st = ht.state;
                    bool scratch_copied = false;
                    const auto copy_ht_to_scratch = [&]() -> bool {
                        if (scratch_copied) return true;
                        if (hl_scratch_slot < 0 || need_clean_shot_copy || g_shot_ctrl.IsCaptureActive() ||
                            !g_gpu.io.src[hl_scratch_slot].srv.handle || h_norm_fmt != g_gpu.io.fmt)
                            return false;
                        Tex2D &hl_scratch_tex = g_gpu.io.src[hl_scratch_slot];
                        // Invalidate clean-screenshot state on the scratch slot so Pre-UI HUDLess pixels
                        // can never be served as a Post-UI clean screenshot on Present.
                        g_gpu.io.slot_valid[hl_scratch_slot] = false;
                        g_gpu.io.slot_needs_post_signal[hl_scratch_slot] = false;
                        if (g_gpu.io.last_captured_slot == hl_scratch_slot)
                            g_gpu.io.last_captured_slot = (captured_src_slot >= 0) ? captured_src_slot : -1;
                        UpdateAnyPostSubmitPendingLocked();
                        EmitSafeBarrierPair(cmd,
                            ht.res, cur_h_st, resource_usage::copy_source,
                            hl_scratch_tex.res, resource_usage::shader_resource, resource_usage::copy_dest);
                        cmd->copy_resource(ht.res, hl_scratch_tex.res);
                        EmitSafeBarrier(cmd, hl_scratch_tex.res, resource_usage::copy_dest, resource_usage::shader_resource);
                        cur_h_st = resource_usage::copy_source;
                        scratch_copied = true;
                        return true;
                    };

                    if (need_hl_bilateral && (ht.snapshot_key == 0 || hl_bilateral_snap_key != ht.snapshot_key)) {
                        resource_view hl_src = pe.srv;
                        if (hl_src.handle != 0) {
                            EmitSafeBarrier(cmd, ht.res, cur_h_st, resource_usage::shader_resource);
                            cur_h_st = resource_usage::shader_resource;
                        } else if (copy_ht_to_scratch()) {
                            hl_src = g_gpu.io.src[hl_scratch_slot].srv;
                        }
                        if (hl_src.handle != 0) {
                            EmitSafeBarrier(cmd, g_gpu.tex_hlpq_a.res, resource_usage::shader_resource, resource_usage::unordered_access);
                            const resource_view srvs_h[3] = { hl_src, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv };
                            const resource_view uavs_h[1] = { g_gpu.tex_hlpq_b.uav };
                            DispatchStage(cmd, SelectHlHStageLocked(cb_h), cb_h, srvs_h, 3, uavs_h, 1, smps,
                                          (cb_h.HalfWidth + 31u) / 32u, (cb_h.HalfHeight + 3u) / 4u, 1, false, nullptr);

                            EmitSafeBarrier(cmd, g_gpu.tex_hlpq_b.res, resource_usage::unordered_access, resource_usage::shader_resource);
                            const resource_view srvs_v[2] = { g_gpu.tex_hlpq_b.srv, g_gpu.tex_boost_params.srv };
                            const resource_view uavs_v[1] = { g_gpu.tex_hlpq_a.uav };
                            DispatchStage(cmd, g_gpu.st_hl_v, cb_h, srvs_v, 2, uavs_v, 1, smps,
                                          (cb_h.HalfWidth + 15u) / 16u, (cb_h.HalfHeight + 127u) / 128u, 1, false, nullptr);
                            EmitSafeBarrierPair(cmd,
                                g_gpu.tex_hlpq_b.res, resource_usage::shader_resource, resource_usage::unordered_access,
                                g_gpu.tex_hlpq_a.res, resource_usage::unordered_access, resource_usage::shader_resource);
                            hl_bilateral_snap_key = ht.snapshot_key;
                            if (out_hl_stats) out_hl_stats->bilateral_runs++;
                        }
                    }

                    if (pe.uav.handle != 0) {
                        EmitSafeBarrier(cmd, ht.res, cur_h_st, resource_usage::unordered_access);
                        const resource_view srvs_ip[7] = {
                            g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                            g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                            g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                        };
                        const resource_view uavs_ip[1] = { pe.uav };
                        DispatchStage(cmd, SelectMainInPlaceStageLocked(cb_h), cb_h, srvs_ip, 7, uavs_ip, 1, smps,
                                      (cb_h.BufferWidth + 15u) / 16u, (cb_h.BufferHeight + 15u) / 16u, 1, false, nullptr);
                        if (out_hl_stats) out_hl_stats->uav_dispatches++;
                        record_leaf_diag(pe, 1u);
                        if (has_next_matching_sibling) {
                            EmitSafeBarrier(cmd, ht.res, resource_usage::unordered_access, resource_usage::copy_source);
                            cached_hl_snap_key = ht.snapshot_key;
                            cached_hl_norm_fmt = h_norm_fmt;
                            cached_hl_src = ht.res;
                            cached_hl_orig_state = ht.state;
                            cached_hl_in_copy_source = true;
                        } else {
                            EmitSafeBarrier(cmd, ht.res, resource_usage::unordered_access, ht.state);
                        }
                    } else if (h_norm_fmt == g_gpu.io.fmt && out_tex.uav.handle != 0) {
                        resource_view replay_src = pe.srv;
                        bool used_copy_in = false;
                        if (replay_src.handle != 0) {
                            EmitSafeBarrier(cmd, ht.res, cur_h_st, resource_usage::shader_resource);
                            cur_h_st = resource_usage::shader_resource;
                        } else if (copy_ht_to_scratch()) {
                            replay_src = g_gpu.io.src[hl_scratch_slot].srv;
                            used_copy_in = true;
                        }
                        if (replay_src.handle != 0) {
                            const resource_view srvs_m[8] = {
                                replay_src, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                                g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                                g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                            };
                            const resource_view uavs_m[1] = { out_tex.uav };
                            DispatchStage(cmd, SelectMainStageLocked(cb_h), cb_h, srvs_m, 8, uavs_m, 1, smps,
                                          (cb_h.BufferWidth + 15u) / 16u, (cb_h.BufferHeight + 15u) / 16u, 1, false, nullptr);
                            if (out_hl_stats) {
                                if (used_copy_in) out_hl_stats->copy_in_dispatches++;
                                else out_hl_stats->srv_out_dispatches++;
                            }
                            record_leaf_diag(pe, used_copy_in ? 3u : 2u);
                            EmitSafeBarrierPair(cmd,
                                out_tex.res, resource_usage::unordered_access, resource_usage::copy_source,
                                ht.res, cur_h_st, resource_usage::copy_dest);
                            cmd->copy_resource(out_tex.res, ht.res);
                            if (has_next_matching_sibling) {
                                EmitSafeBarrier(cmd, ht.res, resource_usage::copy_dest, ht.state);
                                cached_hl_snap_key = ht.snapshot_key;
                                cached_hl_norm_fmt = h_norm_fmt;
                                cached_hl_src = { 0 };
                                out_tex_in_copy_source = true;
                            } else {
                                EmitSafeBarrierPair(cmd,
                                    out_tex.res, resource_usage::copy_source, resource_usage::unordered_access,
                                    ht.res, resource_usage::copy_dest, ht.state);
                            }
                        } else {
                            EmitSafeBarrier(cmd, ht.res, cur_h_st, ht.state);
                            record_leaf_diag(pe, 0u);
                        }
                    } else {
                        EmitSafeBarrier(cmd, ht.res, cur_h_st, ht.state);
                        record_leaf_diag(pe, 0u);
                    }
                }
                flush_held_copy_sources();
            }

            // Restore SRVs back to UAV initial states for next frame
            EmitD3D12Barriers(cmd, 7, bar_main, u_srv, u_uav);
        }

        if (ts_slot >= 0) {
            cmd->end_query(g_gpu.ts_heap, query_type::timestamp, static_cast<uint32_t>(ts_slot * 2 + 1));
            cmd->copy_query_heap_results(g_gpu.ts_heap, query_type::timestamp,
                                         static_cast<uint32_t>(ts_slot * 2), 2u,
                                         g_gpu.ts_readback, static_cast<uint64_t>(ts_slot) * 2ull * sizeof(uint64_t),
                                         sizeof(uint64_t));
            if (tr) {
                tr->pending_ts_slot = ts_slot;
                g_gpu.ts_in_flight[ts_slot] = true;
                g_gpu.ts_needs_post_signal[ts_slot] = false;
            } else if (is_immediate && imm_queue) {
                g_gpu.ts_in_flight[ts_slot] = true;
                g_gpu.ts_fence_token[ts_slot] = 0;
                g_gpu.ts_fence_val[ts_slot] = 0;
                g_gpu.ts_needs_post_signal[ts_slot] = false;
                g_gpu.last_imm_ts_slot = ts_slot;
            }
        }
    }

    if (d3d11_saved) {
        d3d11_save.Restore();
    } else if (tr && touched_compute_state) {
        const bool can_restore_rtvs = (target_state != resource_usage::present) &&
                                      ((target_state & resource_usage::render_target) != resource_usage::undefined);
        bool target_was_bound_rtv = false;
        if (!can_restore_rtvs && tr->curr_rtv_count > 0) {
            for (uint32_t r = 0; r < tr->curr_rtv_count; ++r) {
                if (tr->curr_rtv_res[r] == target_res.handle) {
                    target_was_bound_rtv = true;
                    break;
                }
            }
        }
        RestoreD3D12State(cmd, *tr, !target_was_bound_rtv, &d3d12_heap_snap);
    }

    return true;
}

// ============================================================================
// 7. Barrier Pre-FG Trigger + ExecuteCommandList Fence Signal
// ============================================================================

void OnBarrier(command_list *cmd, uint32_t count, const resource *resources,
               const resource_usage *old_states, const resource_usage *new_states) {
    if (!TrackingActive()) return;
    if (!cmd || !resources || !old_states || !new_states || count == 0) return;

    device *dev = cmd->get_device();
    if (!dev || IsOtherDevice(dev)) return;

    // [W2-4] D3D12 Enhanced Barriers Safe Guard:
    // ReShade 6.8.0 maps CL7::Barrier D3D12_BARRIER_ACCESS_NO_ACCESS to resource_usage::undefined (0)
    // while legacy ResourceBarrier maps D3D12_RESOURCE_STATE_COMMON to resource_usage::general and
    // aliasing barriers to undefined -> general. Ignore legacy common/present states and disarm Pre-FG
    // injection on Enhanced-Barrier full-res HDR resources so Standard Present runs safely instead.
    if (dev->get_api() == device_api::d3d12) {
        auto is_eb_barrier = [](resource_usage o, resource_usage n) -> bool {
            return (n == resource_usage::undefined) ||
                   (o == resource_usage::undefined && n != resource_usage::general && n != resource_usage::present);
        };
        bool any_eb_candidate = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (!resources[i].handle) continue;
            if (is_eb_barrier(old_states[i], new_states[i])) {
                any_eb_candidate = true;
                break;
            }
        }
        if (any_eb_candidate) {
            const uint32_t bw = g_gpu.bb_width.load(std::memory_order_acquire);
            const uint32_t bh = g_gpu.bb_height.load(std::memory_order_acquire);
            bool fullres_eb = false;
            {
                std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t rh = resources[i].handle;
                    if (!rh || !is_eb_barrier(old_states[i], new_states[i]))
                        continue;
                    if (g_swapchain_backbuffers.find(rh) != g_swapchain_backbuffers.end()) {
                        fullres_eb = true;
                        break;
                    }
                    auto it = g_fullres_resources.find(rh);
                    if (it != g_fullres_resources.end() &&
                        IsSwapchainHdrFormat(it->second.fmt) &&
                        (bw == 0 || bh == 0 || (it->second.width == bw && it->second.height == bh))) {
                        fullres_eb = true;
                        break;
                    }
                }
            }
            if (!fullres_eb) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t rh = resources[i].handle;
                    if (!rh || !is_eb_barrier(old_states[i], new_states[i]))
                        continue;
                    const resource_desc rd = dev->get_resource_desc(resources[i]);
                    if (rd.type == resource_type::texture_2d &&
                        IsSwapchainHdrFormat(rd.texture.format) &&
                        (bw == 0 || bh == 0
                            ? (rd.texture.width >= 640u && rd.texture.height >= 360u)
                            : (rd.texture.width == bw && rd.texture.height == bh))) {
                        fullres_eb = true;
                        break;
                    }
                }
            }
            if (fullres_eb) {
                if (!g_enhanced_barriers_detected.exchange(true, std::memory_order_acq_rel)) {
                    g_tracking_epoch.fetch_add(1, std::memory_order_acq_rel);
                    {
                        std::lock_guard<std::mutex> dlock(g_det.mutex);
                        g_det.ResetAllLocked();
                        g_det.allow_standard_fallback = true;
                    }
                    g_gpu.running_prefg.store(false, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> glock(g_gpu.mutex);
                        g_gpu.status_note = "Enhanced Barriers detected — using safe Standard mode";
                    }
                    reshade::log::message(reshade::log::level::info,
                        "FO32U2P_EOTF_PreFG: Enhanced Barriers detected — disarming Pre-FG injection and using safe Standard mode.");
                }
                return;
            }
        }
    }

    CmdTrack *tr = FindCmdTrack(cmd);
    if (!IsCmdDirectCached(cmd, tr)) return;

    if (tr && dev->get_api() == device_api::d3d12)
        InvalidateTransitionedRenderTargets(dev, tr, count, resources, new_states);

    // W2-1: Intra-CL compute UAV write directly to real DXGI swapchain backbuffer (matching WuWa).
    if (tr && tr->transitioned_fullres_count > 0 &&
        !g_det.has_locked_ring.load(std::memory_order_acquire)) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t rh = resources[i].handle;
            if (!rh) continue;
            const resource_usage o = old_states[i];
            const resource_usage n = new_states[i];
            if (o != n && ((n & resource_usage::unordered_access) != resource_usage::undefined)) {
                bool is_bb = false;
                {
                    std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
                    is_bb = (g_swapchain_backbuffers.find(rh) != g_swapchain_backbuffers.end());
                }
                if (is_bb) {
                    tr->wrote_swapchain_bb = true;
                    g_det.NoteSwapchainBackbufferDraw(*tr);
                }
            }
        }
    }

    g_det.TrackWriteStateBarriers(count, resources, old_states, new_states,
                                  IsDiagLogActive(), "FO32U2P_EOTF_PreFG");
    g_det.UpdateDerivedBarriers(count, resources, old_states, new_states,
                                [tr](uint64_t root_rh) { return tr && tr->IsRtvBound(root_rh); });

    if (!IsTrackValid(tr) || tr->in_render_pass) return;

    const uint32_t bw  = g_gpu.bb_width.load(std::memory_order_acquire);
    const uint32_t bh  = g_gpu.bb_height.load(std::memory_order_acquire);
    const format   bbf = NormalizeColorViewFormat(static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire)));
    if (bw == 0 || bh == 0 || !IsSwapchainHdrFormat(bbf)) return;

    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t rh = resources[i].handle;
        if (!rh) continue;

        const resource_usage o = old_states[i];
        const resource_usage n = new_states[i];
        const bool o_is_present = (o == resource_usage::present);
        const bool n_is_present = (n == resource_usage::present);
        const bool is_rtv_handoff = !o_is_present && ((o & resource_usage::render_target) != resource_usage::undefined);
        const bool was_written_usage =
            is_rtv_handoff ||
            (!o_is_present && ((o & (resource_usage::unordered_access | resource_usage::copy_dest)) != resource_usage::undefined));
        const bool is_handoff =
            n_is_present ||
            (((n & (resource_usage::general | resource_usage::copy_source | resource_usage::shader_resource)) != resource_usage::undefined) &&
             ((n & (resource_usage::render_target | resource_usage::copy_dest | resource_usage::unordered_access)) == resource_usage::undefined));
        if (!was_written_usage || !is_handoff || o == n)
            continue;

        format res_norm_fmt = format::unknown;
        {
            std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
            if (g_swapchain_backbuffers.find(rh) == g_swapchain_backbuffers.end()) {
                auto it = g_fullres_resources.find(rh);
                if (it != g_fullres_resources.end() &&
                    it->second.width == bw && it->second.height == bh &&
                    IsSwapchainHdrFormat(it->second.fmt))
                    res_norm_fmt = NormalizeColorViewFormat(it->second.fmt);
            }
        }
        if (res_norm_fmt == format::unknown) continue;

        bool should_trigger = false;
        const bool diag_on = IsDiagLogActive();
        bool diag_skip_boosted = false;
        bool diag_skip_non_rtv = false;
        bool diag_wait_final = false;
        bool evicted_clean_shot = false;
        bool prev_boosted_this_native = false;
        bool prev_last_boost_was_fullframe = false;
        uint32_t diag_h_idx = 0;
        uint32_t diag_h_target = 1;
        uint32_t diag_promoted_n = 0;
        uint32_t diag_pruned_consumed = 0;
        std::vector<DerivedReplayTarget> hudless_replays;
        std::vector<DerivedReplayTarget> pruned_leaves;
        {
            std::lock_guard<std::mutex> dlock(g_det.mutex);
            if (g_det.disqualified_this_frame.find(rh) != g_det.disqualified_this_frame.end() ||
                g_det.known_midframe_resources.find(rh) != g_det.known_midframe_resources.end())
                continue;

            const bool rtv_ok = is_rtv_handoff || (tr && tr->WasRtvWritten(rh));

            g_det.transitioned_this_frame.insert(rh);
            g_det.has_transitioned_this_frame.store(true, std::memory_order_relaxed);
            if (tr) tr->MarkTransitioned(rh);

            auto &cand = g_det.candidates[rh];
            cand.norm_fmt = res_norm_fmt;
            cand.exact_bbf_match = (res_norm_fmt == bbf);
            if (rtv_ok)
                cand.seen_rtv_write = true;

            const bool in_ring = (g_det.locked_ring.find(rh) != g_det.locked_ring.end());
            bool active_ring_continuation = false;
            if (in_ring && !rtv_ok) {
                auto sit = g_det.ring_slots.find(rh);
                if (sit != g_det.ring_slots.end() && sit->second.handoff_idx > 0 &&
                    !g_det.IsSlotReadyForNewFrameLocked(sit->second)) {
                    active_ring_continuation = true;
                }
            }
            if (g_det.locked_ring_rtv_only && !rtv_ok && !active_ring_continuation) {
                diag_skip_non_rtv = diag_on;
            } else if (in_ring) {
                // Only trigger on buffers verified in OnPresent (never speculatively insert mid-frame RTs here)
                {
                    auto &slot = g_det.BeginOrAdvanceRingSlotLocked(rh, /*video_mode_now=*/false, diag_promoted_n);
                    evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
                    diag_h_idx = slot.handoff_idx;
                    diag_h_target = g_det.EffectiveSlotTargetLocked(slot);

                    const bool already_boosted =
                        slot.boosted ||
                        (g_det.boosted_resources.find(rh) != g_det.boosted_resources.end());
                    const bool gate_ok = g_det.locked_ring_rtv_only
                        ? !already_boosted
                        : (!g_det.boosted_this_native_frame && !already_boosted);

                    if (gate_ok && diag_h_idx >= diag_h_target) {
                        prev_boosted_this_native = g_det.boosted_this_native_frame;
                        prev_last_boost_was_fullframe = g_det.last_boost_was_fullframe;
                        slot.boosted = true;
                        g_det.boosted_this_native_frame = true;
                        g_det.last_boost_was_fullframe = true;
                        g_det.boosted_resources[rh] = g_det.present_seq;
                        should_trigger = true;
                        diag_pruned_consumed = g_det.CollectHudlessReplaysLocked(
                            rh, cmd, diag_h_idx, slot.last_handoff_epoch, diag_on, hudless_replays, pruned_leaves);
                        g_det.RefreshBoostedFastLocked();
                    } else if (gate_ok && diag_h_idx < diag_h_target) {
                        diag_wait_final = diag_on;
                    } else if (already_boosted) {
                        diag_skip_boosted = diag_on;
                    }
                }
            }
        }
        if (evicted_clean_shot)
            g_shot_ctrl.ReleaseCleanSlotClaim();

        if (diag_on && diag_promoted_n != 0) {
            char msg[192] = {};
            std::snprintf(msg, sizeof(msg),
                "FO32U2P_EOTF_PreFG [diag]: Learned multi-handoff count=%u per native frame",
                diag_promoted_n);
            reshade::log::message(reshade::log::level::info, msg);
        }

        if (diag_skip_non_rtv || diag_skip_boosted || diag_wait_final) {
            char msg[192] = {};
            if (diag_wait_final) {
                std::snprintf(msg, sizeof(msg),
                    "FO32U2P_EOTF_PreFG [diag]: Waiting for final Post-UI handoff res=0x%llX old=0x%X new=0x%X (%u/%u)",
                    static_cast<unsigned long long>(rh),
                    static_cast<unsigned int>(o),
                    static_cast<unsigned int>(n),
                    diag_h_idx, diag_h_target);
            } else {
                std::snprintf(msg, sizeof(msg),
                    "FO32U2P_EOTF_PreFG [diag]: Skipped barrier res=0x%llX old=0x%X new=0x%X reason=%s",
                    static_cast<unsigned long long>(rh),
                    static_cast<unsigned int>(o),
                    static_cast<unsigned int>(n),
                    diag_skip_boosted ? "already_boosted" : "non_rtv_handoff");
            }
            reshade::log::message(reshade::log::level::info, msg);
        }

        if (should_trigger) {
            const bool claimed_clean = g_shot_ctrl.TryClaimCleanSlotCapture();
            const bool capture_only =
                !g_addon_active_fast.load(std::memory_order_acquire) ||
                (claimed_clean && g_shot_ctrl.IsImmediateFallback());
            HudlessReplayStats hl_stats{};
            hl_stats.pruned_consumed = diag_pruned_consumed;
            const bool ran = RunBoostOnTarget(cmd, resources[i], n, false, nullptr, capture_only,
                                              hudless_replays.empty() ? nullptr : &hudless_replays,
                                              diag_on ? &hl_stats : nullptr,
                                              /*force_clean_copy=*/claimed_clean);
            if (ran) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    g_det.presents_without_prefg = 0;
                    g_det.native_eofs_without_prefg = 0;
                    g_det.last_prefg_boost_ms = GetSteadyNowMs();
                    g_det.allow_standard_fallback = false;
                }
                g_gpu.running_prefg.store(true, std::memory_order_release);
                if (diag_on) {
                    char msg[320] = {};
                    std::snprintf(msg, sizeof(msg),
                        "FO32U2P_EOTF_PreFG [diag]: Triggered Pre-FG boost res=0x%llX old=0x%X new=0x%X handoff=%u/%u hudless_replays=%zu (uav=%u srv_out=%u copy_in=%u dma=%u bilat=%u pruned=%u) main_uav=%d capture_only=%d",
                        static_cast<unsigned long long>(rh),
                        static_cast<unsigned int>(o),
                        static_cast<unsigned int>(n),
                        diag_h_idx, diag_h_target,
                        hudless_replays.size(),
                        hl_stats.uav_dispatches,
                        hl_stats.srv_out_dispatches,
                        hl_stats.copy_in_dispatches,
                        hl_stats.dma_copies,
                        hl_stats.bilateral_runs,
                        hl_stats.pruned_consumed,
                        hl_stats.main_used_uav ? 1 : 0,
                        capture_only ? 1 : 0);
                    reshade::log::message(reshade::log::level::info, msg);
                    static constexpr const char *kPathNames[5] = { "skip", "uav", "srv_out", "copy_in", "dma" };
                    for (uint32_t li = 0; li < hl_stats.leaf_count && li < 8u; ++li) {
                        const HudlessLeafDiag &ld = hl_stats.leaves[li];
                        const char *pname = (ld.path < 5u) ? kPathNames[ld.path] : "unk";
                        std::snprintf(msg, sizeof(msg),
                            "FO32U2P_EOTF_PreFG [diag]:   HUDless leaf[%u]: res=0x%llX fmt=%u usage=0x%X state=0x%X first=0x%X bar=%u full=%u snap=0x%llX uav=%u srv=%u path=%s",
                            li,
                            static_cast<unsigned long long>(ld.res),
                            ld.fmt, ld.usage, ld.state, ld.first_state,
                            static_cast<unsigned int>(ld.barriers),
                            static_cast<unsigned int>(ld.full_copy),
                            static_cast<unsigned long long>(ld.snap),
                            static_cast<unsigned int>(ld.uav_cap),
                            static_cast<unsigned int>(ld.srv_cap),
                            pname);
                        reshade::log::message(reshade::log::level::info, msg);
                    }
                    for (const auto &pl : pruned_leaves) {
                        const char *preason = (pl.prune_reason == 2u) ? "mid_pass_ui_scratch" : "consumed_before_handoff";
                        std::snprintf(msg, sizeof(msg),
                            "FO32U2P_EOTF_PreFG [diag]:   HUDless leaf[pruned]: res=0x%llX state=0x%X first=0x%X bar=%u full=%u snap=0x%llX reason=%s",
                            static_cast<unsigned long long>(pl.res.handle),
                            static_cast<unsigned int>(pl.state),
                            static_cast<unsigned int>(pl.first_barrier_state),
                            static_cast<unsigned int>(pl.barrier_count),
                            pl.full_copy ? 1u : 0u,
                            static_cast<unsigned long long>(pl.snapshot_key),
                            preason);
                        reshade::log::message(reshade::log::level::info, msg);
                    }
                }
            } else {
                if (claimed_clean)
                    g_shot_ctrl.ReleaseCleanSlotClaim();
                std::lock_guard<std::mutex> dlock(g_det.mutex);
                auto sit = g_det.ring_slots.find(rh);
                if (sit != g_det.ring_slots.end())
                    sit->second.boosted = false;
                g_det.boosted_this_native_frame = prev_boosted_this_native;
                g_det.last_boost_was_fullframe = prev_last_boost_was_fullframe;
                g_det.boosted_resources.erase(rh);
                for (const auto &hl : hudless_replays)
                    g_det.boosted_resources.erase(hl.res.handle);
                g_det.RefreshBoostedFastLocked();
            }
            continue;
        }
    }
}

void OnExecuteCommandList(command_queue *queue, command_list *cmd) {
    if (t_in_addon_dispatch || !queue || !cmd) return;
    device *qdev = queue->get_device();
    if (!IsD3D12Device(qdev) || IsOtherDevice(qdev)) return;
    const bool is_gfx_queue = (static_cast<uint32_t>(queue->get_type() & command_queue_type::graphics) != 0);
    if (is_gfx_queue)
        g_queue.store(queue, std::memory_order_release);

    CmdTrack *tr = FindCmdTrack(cmd);
    const uint64_t qkey = GetQueueNativeKey(queue);
    const bool need_reg_queue = is_gfx_queue && !g_gpu.IsKnownExecQueueKey(qkey);

    if (!tr) {
        if (need_reg_queue) {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            GetOrCreateQueueFenceLocked(qdev, queue);
        }
        return;
    }

    const uint64_t cl_closed_seq = tr->closed_exec_seq;
    tr->closed_exec_seq = 0;

    const bool wrote_sc_bb = tr->wrote_swapchain_bb;
    tr->wrote_swapchain_bb = false;
    g_det.ProcessExecuteCommandList(
        tr->written_fullres.data(), tr->written_fullres_count,
        tr->rtv_written_fullres.data(), tr->rtv_written_fullres_count,
        tr->transitioned_fullres.data(), tr->transitioned_fullres_count,
        wrote_sc_bb);
    tr->written_fullres_count = 0;
    tr->rtv_written_fullres_count = 0;
    tr->transitioned_fullres_count = 0;

    const int src_slot = tr->pending_src_slot;
    const int ts_slot  = tr->pending_ts_slot;
    const bool gpu_write = tr->pending_gpu_write;
    tr->pending_src_slot  = -1;
    tr->pending_ts_slot   = -1;
    tr->pending_gpu_write = false;
    if (!gpu_write && src_slot < 0 && ts_slot < 0) {
        if (need_reg_queue || (is_gfx_queue && g_gpu.any_post_submit_pending.load(std::memory_order_acquire))) {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            QueueFenceState *qf = GetOrCreateQueueFenceLocked(qdev, queue);
            if (qf && g_gpu.any_post_submit_pending.load(std::memory_order_acquire) &&
                cl_closed_seq >= g_gpu.pending_post_signal_arm_seq) {
                StampPendingPostSubmitFencesLocked(qdev, qf->token);
            }
        }
        return;
    }

    std::lock_guard<std::mutex> glock(g_gpu.mutex);
    if (QueueFenceState *cur_qf = GetOrCreateQueueFenceLocked(qdev, queue)) {
        if (g_gpu.any_post_submit_pending.load(std::memory_order_acquire) &&
            cl_closed_seq >= g_gpu.pending_post_signal_arm_seq) {
            StampPendingPostSubmitFencesLocked(qdev, cur_qf->token);
        }
        g_gpu.last_worker_queue_token = cur_qf->token;
    }
    uint64_t f_tok = 0;
    uint64_t f_val = 0;
    if (SignalQueueFenceLocked(qdev, queue, f_tok, f_val, /*allow_api_flush=*/false)) {
        g_gpu.last_worker_queue_token = f_tok;
        bool armed_post_signal = false;
        if (gpu_write) {
            g_gpu.last_writer_queue_token = f_tok;
            g_gpu.last_writer_fence_val   = f_val;
            g_gpu.writer_queue_needs_post_signal = true;
            armed_post_signal = true;
        }
        if (src_slot >= 0 && src_slot < 2) {
            g_gpu.io.slot_fence_token[src_slot]       = f_tok;
            g_gpu.io.slot_fence_val[src_slot]         = f_val;
            g_gpu.io.slot_needs_post_signal[src_slot] = true;
            g_gpu.io.slot_valid[src_slot]             = true;
            g_gpu.io.last_captured_slot               = src_slot;
            armed_post_signal = true;
        }
        if (ts_slot >= 0 && ts_slot < static_cast<int>(GpuState::kTsSlots)) {
            g_gpu.ts_fence_token[ts_slot]       = f_tok;
            g_gpu.ts_fence_val[ts_slot]         = f_val;
            g_gpu.ts_needs_post_signal[ts_slot] = true;
            armed_post_signal = true;
        }
        if (armed_post_signal)
            g_gpu.pending_post_signal_arm_seq = g_exec_batch_seq.fetch_add(1, std::memory_order_acq_rel) + 1ull;
        UpdateAnyPostSubmitPendingLocked();
    } else if (ts_slot >= 0 && ts_slot < static_cast<int>(GpuState::kTsSlots)) {
        g_gpu.ts_in_flight[ts_slot]         = false;
        g_gpu.ts_fence_token[ts_slot]       = 0;
        g_gpu.ts_fence_val[ts_slot]         = 0;
        g_gpu.ts_needs_post_signal[ts_slot] = false;
    }
}

// ============================================================================
// 8. Swapchain / Present / ReShadePresent Lifecycle
// ============================================================================

bool IsSwapchainBigEnough(swapchain *sc) {
    if (!sc) return false;
    device *dev = sc->get_device();
    const resource bb = sc->get_current_back_buffer();
    if (!dev || !bb.handle) return false;
    const resource_desc desc = dev->get_resource_desc(bb);
    return desc.type == resource_type::texture_2d &&
           desc.texture.width >= 640u &&
           desc.texture.height >= 360u;
}

bool IsPrimarySwapchain(swapchain *sc) {
    if (!sc) return false;
    swapchain *primary_sc = g_primary_swapchain.load(std::memory_order_acquire);
    if (primary_sc != nullptr)
        return sc == primary_sc;
    void *sc_hwnd = sc->get_hwnd();
    if (effect_runtime *rt = g_runtime.load(std::memory_order_acquire)) {
        void *rt_hwnd = rt->get_hwnd();
        if (rt_hwnd != nullptr && sc_hwnd != nullptr)
            return sc_hwnd == rt_hwnd;
    }
    void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);
    if (main_hwnd != nullptr && sc_hwnd != nullptr)
        return sc_hwnd == main_hwnd;
    return true;
}

void UpdateSwapchainMetadata(swapchain *sc) {
    if (!sc) return;
    g_gpu.bb_color_space.store(static_cast<int>(sc->get_color_space()), std::memory_order_release);

    const resource bb = sc->get_current_back_buffer();
    if (!bb.handle) return;
    device *dev = sc->get_device();
    if (!dev) return;

    const uint32_t prev_w = g_gpu.bb_width.load(std::memory_order_relaxed);
    const uint32_t prev_h = g_gpu.bb_height.load(std::memory_order_relaxed);
    const uint32_t prev_f = g_gpu.bb_format.load(std::memory_order_relaxed);
    bool meta_changed = (prev_w == 0 || prev_h == 0 || prev_f == 0);

    const resource_desc desc = dev->get_resource_desc(bb);
    if (desc.texture.width != prev_w ||
        desc.texture.height != prev_h ||
        static_cast<uint32_t>(desc.texture.format) != prev_f) {
        g_gpu.bb_width.store(desc.texture.width, std::memory_order_release);
        g_gpu.bb_height.store(desc.texture.height, std::memory_order_release);
        g_gpu.bb_format.store(static_cast<uint32_t>(desc.texture.format), std::memory_order_release);
        meta_changed = true;
    }

    const uint32_t bb_count = sc->get_back_buffer_count();
    uint64_t bbs[16] = {};
    uint32_t valid_bbs = 0;
    for (uint32_t i = 0; i < bb_count && valid_bbs < 16u; ++i) {
        const resource r = sc->get_back_buffer(i);
        if (r.handle) bbs[valid_bbs++] = r.handle;
    }
    bool bbs_changed = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        if (g_swapchain_backbuffers.size() != valid_bbs) {
            bbs_changed = true;
        } else {
            for (uint32_t i = 0; i < valid_bbs; ++i) {
                if (g_swapchain_backbuffers.find(bbs[i]) == g_swapchain_backbuffers.end()) {
                    bbs_changed = true;
                    break;
                }
            }
        }
    }
    std::vector<uint64_t> old_bbs;
    if (bbs_changed) {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        old_bbs.reserve(g_swapchain_backbuffers.size());
        for (uint64_t old_h : g_swapchain_backbuffers) {
            bool still_live = false;
            for (uint32_t i = 0; i < valid_bbs; ++i) {
                if (bbs[i] == old_h) { still_live = true; break; }
            }
            if (!still_live)
                old_bbs.push_back(old_h);
        }
        g_swapchain_backbuffers.clear();
        for (uint32_t i = 0; i < valid_bbs; ++i)
            g_swapchain_backbuffers.insert(bbs[i]);
        meta_changed = true;
    }
    if (!old_bbs.empty()) {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        bool evicted_any = false;
        for (uint64_t old_h : old_bbs) {
            auto sit = g_gpu.target_srv_cache.find(old_h);
            if (sit != g_gpu.target_srv_cache.end()) {
                if (sit->second.handle)
                    RetireResourceViewLocked(dev, sit->second, true);
                g_gpu.target_srv_cache.erase(sit);
                evicted_any = true;
            }
            auto uit = g_gpu.target_uav_cache.find(old_h);
            if (uit != g_gpu.target_uav_cache.end()) {
                if (uit->second.handle)
                    RetireResourceViewLocked(dev, uit->second, true);
                g_gpu.target_uav_cache.erase(uit);
                evicted_any = true;
            }
        }
        if (evicted_any)
            g_gpu.RefreshTargetCacheFastLocked();
    }

    // Refresh DXGI output color-space fallback every 2s when ReShade reports color_space::unknown
    // so live Windows HDR toggles (Win+Alt+B) are detected without per-frame COM spam.
    const bool cs_is_unknown = (sc->get_color_space() == color_space::unknown);
    bool need_dxgi_probe = meta_changed;
    if (!need_dxgi_probe && cs_is_unknown) {
        const uint64_t now_ms = GetSteadyNowMs();
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        if (g_gpu.last_dxgi_output_probe_ms == 0 ||
            (now_ms >= g_gpu.last_dxgi_output_probe_ms && (now_ms - g_gpu.last_dxgi_output_probe_ms) >= 2000ull)) {
            g_gpu.last_dxgi_output_probe_ms = now_ms;
            need_dxgi_probe = true;
        }
    }

    if (need_dxgi_probe) {
        bool supports_srv = false;
        bool supports_uav = false;
        color_space out_fallback = color_space::unknown;
        if (const uint64_t nat = sc->get_native()) {
            const device_api api = dev->get_api();
            if (api == device_api::d3d12 || api == device_api::d3d11) {
                auto *dxgi_sc = reinterpret_cast<IDXGISwapChain *>(nat);
                if (meta_changed) {
                    DXGI_SWAP_CHAIN_DESC scd = {};
                    if (SUCCEEDED(dxgi_sc->GetDesc(&scd))) {
                        supports_srv = ((scd.BufferUsage & DXGI_USAGE_SHADER_INPUT) != 0);
                        supports_uav = ((scd.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) != 0);
                    }
                }
                IDXGIOutput *out = nullptr;
                if (SUCCEEDED(dxgi_sc->GetContainingOutput(&out)) && out != nullptr) {
                    IDXGIOutput6 *out6 = nullptr;
                    if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&out6))) && out6 != nullptr) {
                        DXGI_OUTPUT_DESC1 od1 = {};
                        if (SUCCEEDED(out6->GetDesc1(&od1))) {
                            if (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                                out_fallback = color_space::hdr10_pq;
                            else if (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
                                out_fallback = color_space::scrgb;
                            else if (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
                                out_fallback = color_space::srgb;
                        }
                        out6->Release();
                    }
                    out->Release();
                }
            }
        }
        if (meta_changed) {
            g_gpu.bb_supports_srv.store(supports_srv, std::memory_order_release);
            g_gpu.bb_supports_uav.store(supports_uav, std::memory_order_release);
        }
        g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(out_fallback), std::memory_order_release);
        {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            g_gpu.last_dxgi_output_probe_ms = GetSteadyNowMs();
            if (meta_changed && g_gpu.status_note == "Waiting for swapchain...")
                g_gpu.status_note.clear();
        }
    }
}

void OnInitDevice(device *dev) {
    if (!dev) return;
    const device_api api = dev->get_api();
    if (api != device_api::d3d12 && api != device_api::d3d11)
        return;
    device *primary_dev = g_primary_device.load(std::memory_order_acquire);
    if (primary_dev != nullptr && primary_dev != dev)
        return; // Ignore secondary/helper devices (e.g. D3D11On12 / WMF / probe) once primary is latched
    g_is_d3d12_fast.store(api == device_api::d3d12, std::memory_order_release);
    g_enhanced_barriers_detected.store(false, std::memory_order_release);
}

void OnInitSwapchain(swapchain *sc, bool) {
    if (!sc) return;
    swapchain *cur_primary = g_primary_swapchain.load(std::memory_order_acquire);
    if (!IsSwapchainBigEnough(sc)) {
        if (cur_primary == sc)
            UpdateSwapchainMetadata(sc);
        return; // Ignore tiny (<640x360) splash/launcher/hidden swapchains
    }

    void *sc_hwnd = sc->get_hwnd();
    void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);
    effect_runtime *rt = g_runtime.load(std::memory_order_acquire);
    void *rt_hwnd = rt ? rt->get_hwnd() : nullptr;

    bool replacing_primary_sc = false;
    if (cur_primary == nullptr) {
        if (rt_hwnd != nullptr && sc_hwnd != nullptr && sc_hwnd != rt_hwnd)
            return;
        if (main_hwnd != nullptr && sc_hwnd != nullptr && sc_hwnd != main_hwnd)
            return;
        g_primary_swapchain.store(sc, std::memory_order_release);
        if (sc_hwnd != nullptr)
            g_main_hwnd.store(sc_hwnd, std::memory_order_release);
    } else if (cur_primary != sc) {
        const bool same_hwnd = (sc_hwnd != nullptr) &&
            ((main_hwnd != nullptr && sc_hwnd == main_hwnd) || (rt_hwnd != nullptr && sc_hwnd == rt_hwnd));
        if (!same_hwnd)
            return;
        // Same-HWND replacement (Swapchain B created before old Swapchain A is released):
        // promote B immediately so OnDestroySwapchain(A) cannot wipe B's live state.
        g_primary_swapchain.store(sc, std::memory_order_release);
        replacing_primary_sc = true;
    }

    device *sdev = sc->get_device();
    if (replacing_primary_sc) {
        g_gpu.running_prefg.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            if (g_gpu.dev != nullptr && sdev != g_gpu.dev)
                DestroyResolutionTexturesLocked(g_gpu.dev, true);
            else if (sdev != nullptr)
                DestroyTargetSrvCacheLocked(sdev, true);
        }
        {
            std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
            g_swapchain_backbuffers.clear();
        }
        {
            std::lock_guard<std::mutex> dlock(g_det.mutex);
            g_det.ResetAllLocked();
        }
    }

    if (sdev) {
        const device_api api = sdev->get_api();
        if (api == device_api::d3d12 || api == device_api::d3d11) {
            device *prev_dev = g_primary_device.exchange(sdev, std::memory_order_acq_rel);
            if (prev_dev != sdev)
                g_enhanced_barriers_detected.store(false, std::memory_order_release);
            g_is_d3d12_fast.store(api == device_api::d3d12, std::memory_order_release);
        }
    }
    g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(color_space::unknown), std::memory_order_release);
    UpdateSwapchainMetadata(sc);
}

void OnDestroySwapchain(swapchain *sc, bool resize) {
    if (!sc) return;
    swapchain *primary_sc = g_primary_swapchain.load(std::memory_order_acquire);
    if (primary_sc != sc)
        return;

    g_gpu.bb_width.store(0, std::memory_order_relaxed);
    g_gpu.bb_height.store(0, std::memory_order_relaxed);
    g_gpu.bb_format.store(0, std::memory_order_relaxed);
    g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(color_space::unknown), std::memory_order_release);
    g_gpu.last_effective_mode.store(3, std::memory_order_release);
    g_gpu.running_prefg.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        DestroyResolutionTexturesLocked(sc->get_device(), true);
    }
    {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_swapchain_backbuffers.clear();
    }
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.ResetAllLocked();
    }
    if (!resize) {
        g_primary_swapchain.compare_exchange_strong(primary_sc, nullptr, std::memory_order_acq_rel);
        if (void *sc_hwnd = sc->get_hwnd()) {
            void *expected = sc_hwnd;
            g_main_hwnd.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        }
    }
}

void OnInitEffectRuntime(effect_runtime *runtime) {
    if (!runtime) return;
    void *rt_hwnd = runtime->get_hwnd();
    void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);
    if (main_hwnd != nullptr && rt_hwnd != nullptr && rt_hwnd != main_hwnd)
        return;

    device *rdev = runtime->get_device();
    if (rdev && runtime->get_back_buffer_count() > 0) {
        const resource bb0 = runtime->get_back_buffer(0);
        if (bb0.handle) {
            const resource_desc bd = rdev->get_resource_desc(bb0);
            if (bd.texture.width < 640u || bd.texture.height < 360u)
                return;
        }
    }

    g_runtime.store(runtime, std::memory_order_release);
    if (rt_hwnd != nullptr)
        g_main_hwnd.store(rt_hwnd, std::memory_order_release);
    if (rdev) {
        const device_api api = rdev->get_api();
        if (api == device_api::d3d12 || api == device_api::d3d11) {
            device *prev_dev = g_primary_device.exchange(rdev, std::memory_order_acq_rel);
            if (prev_dev != rdev)
                g_enhanced_barriers_detected.store(false, std::memory_order_release);
            g_is_d3d12_fast.store(api == device_api::d3d12, std::memory_order_release);
        }
    }
    if (command_queue *q = runtime->get_command_queue())
        g_queue.store(q, std::memory_order_release);
    g_shot_ctrl.EnsureOverlayRegisteredIfDraining(OnSuppressScreenshotOverlay);
    g_shot_ctrl.InvalidateHotkeyCache();
    LoadSettings(runtime);
}

void OnDestroyEffectRuntime(effect_runtime *runtime) {
    effect_runtime *expected = runtime;
    if (g_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
        g_overlay_open.store(false, std::memory_order_release);
        SetOverlayTextTrackerRegistered(false);
        g_shot_ctrl.OnRuntimeReset(OnSuppressScreenshotOverlay);
        fo32_runtime::FlushAsyncIniSaverSync();
    }
}

void OnDestroyCommandQueue(command_queue *queue) {
    if (!queue) return;
    command_queue *expected = queue;
    g_queue.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    const uint64_t key = GetQueueNativeKey(queue);
    std::lock_guard<std::mutex> glock(g_gpu.mutex);
    auto it = g_gpu.queue_fences.find(key);
    if (it == g_gpu.queue_fences.end()) {
        for (auto scan = g_gpu.queue_fences.begin(); scan != g_gpu.queue_fences.end(); ++scan) {
            if (scan->second.api_queue == queue) {
                it = scan;
                break;
            }
        }
    }
    if (it == g_gpu.queue_fences.end())
        return;

    QueueFenceState qf = it->second;
    g_gpu.queue_fences.erase(it);
    g_gpu.ClearKnownExecQueueKey(qf.native_key);

    device *dev = qf.dev ? qf.dev : (g_gpu.dev ? g_gpu.dev : queue->get_device());
    bool drained = false;
    if (dev && qf.f.handle) {
        ScopedAddonDispatch guard;
        qf.api_queue = queue;
        uint64_t wait_val = qf.next_val;
        if (SignalQueueFenceNativeLocked(dev, qf, /*allow_api_flush=*/false))
            wait_val = qf.next_val;
        if (wait_val > 0) {
            if (dev->get_completed_fence_value(qf.f) < wait_val)
                dev->wait(qf.f, wait_val, 500000000ull);
            drained = (dev->get_completed_fence_value(qf.f) >= wait_val);
        } else {
            drained = true;
        }
        dev->destroy_fence(qf.f);
    }

    for (int s = 0; s < 2; ++s) {
        if (g_gpu.io.slot_fence_token[s] == qf.token) {
            g_gpu.io.slot_fence_token[s] = 0;
            g_gpu.io.slot_fence_val[s] = 0;
            g_gpu.io.slot_needs_post_signal[s] = false;
            if (!drained)
                g_gpu.io.slot_valid[s] = false;
        }
        if (g_gpu.io.slot_reader_token[s] == qf.token) {
            g_gpu.io.slot_reader_token[s] = 0;
            g_gpu.io.slot_reader_val[s] = 0;
        }
    }
    for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
        if (g_gpu.ts_fence_token[s] == qf.token) {
            g_gpu.ts_in_flight[s] = false;
            g_gpu.ts_fence_token[s] = 0;
            g_gpu.ts_fence_val[s] = 0;
            g_gpu.ts_needs_post_signal[s] = false;
        }
    }
    if (g_gpu.last_writer_queue_token == qf.token) {
        g_gpu.last_writer_queue_token = 0;
        g_gpu.last_writer_fence_val = 0;
        g_gpu.writer_queue_needs_post_signal = false;
    }
    if (g_gpu.last_present_queue_token == qf.token)
        g_gpu.last_present_queue_token = 0;
    if (g_gpu.last_worker_queue_token == qf.token)
        g_gpu.last_worker_queue_token = 0;
    UpdateAnyPostSubmitPendingLocked();
}

void OnDestroyDevice(device *dev) {
    if (!dev) return;
    device *primary_dev = g_primary_device.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        const bool is_gpu_dev = (g_gpu.dev != nullptr && g_gpu.dev == dev);
        if (!is_gpu_dev && dev != primary_dev)
            return; // Never let a probe/WMF/D3D11On12 device teardown wipe primary device state
        if (is_gpu_dev)
            DestroyAllGpuLocked(dev);
        else
            DestroyQueueFencesLocked(dev);
    }
    device *expected_primary = dev;
    if (!g_primary_device.compare_exchange_strong(expected_primary, nullptr, std::memory_order_acq_rel))
        return;
    g_primary_swapchain.store(nullptr, std::memory_order_release);
    g_enhanced_barriers_detected.store(false, std::memory_order_release);
    g_runtime.store(nullptr, std::memory_order_release);
    g_main_hwnd.store(nullptr, std::memory_order_release);
    fo32_runtime::ShutdownAsyncIniSaver();
    {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_fullres_resources.clear();
        g_rtv_to_res.clear();
        g_res_to_views.clear();
        g_swapchain_backbuffers.clear();
        g_view_cache_epoch.fetch_add(1, std::memory_order_release);
    }
    {
        std::unique_lock<std::shared_mutex> plock(g_pipe_mutex);
        g_compute_pipelines.clear();
        g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
    }
    std::lock_guard<std::mutex> dlock(g_det.mutex);
    g_det.ResetAllLocked();
}

void ReleaseIdleResolutionTexturesIfNeeded(device *dev) {
    if (!dev) return;
    constexpr auto kIdleReclaimDelay = std::chrono::milliseconds(15000);
    const auto now = std::chrono::steady_clock::now();
    const bool need_active = g_addon_active_fast.load(std::memory_order_acquire);
    const bool shot_active = g_shot_ctrl.IsCaptureActive();

    std::lock_guard<std::mutex> glock(g_gpu.mutex);
    const bool has_res = (g_gpu.res_w != 0 || g_gpu.io.width != 0 ||
                          g_gpu.io.shot_backup.valid() || g_gpu.io.inv_src.valid() || g_gpu.io.inv_out.valid());
    if (need_active || !has_res) {
        g_gpu.idle_timer_armed = false;
    } else if (!g_gpu.idle_timer_armed) {
        g_gpu.idle_since = now;
        g_gpu.idle_timer_armed = true;
    } else if ((now - g_gpu.idle_since) >= kIdleReclaimDelay) {
        DestroyResolutionTexturesLocked(dev, true);
        return;
    }

    const bool has_shot_scratch = (g_gpu.io.shot_backup.valid() || g_gpu.io.inv_src.valid() || g_gpu.io.inv_out.valid());
    if (shot_active || !has_shot_scratch) {
        g_gpu.shot_buf_idle_timer_armed = false;
    } else if (!g_gpu.shot_buf_idle_timer_armed) {
        g_gpu.shot_buf_idle_since = now;
        g_gpu.shot_buf_idle_timer_armed = true;
    } else if ((now - g_gpu.shot_buf_idle_since) >= kIdleReclaimDelay) {
        RetireTexLocked(dev, g_gpu.io.shot_backup, true);
        RetireTexLocked(dev, g_gpu.io.inv_src, true);
        RetireTexLocked(dev, g_gpu.io.inv_out, true);
        g_gpu.shot_buf_idle_timer_armed = false;
    }
}

void PollTelemetryOnPresentLocked(command_queue *queue, device *dev, bool native_eof_tick) {
    if (queue && IsD3D12Device(dev)) {
        if (QueueFenceState *pqf = GetOrCreateQueueFenceLocked(dev, queue))
            g_gpu.last_present_queue_token = pqf->token;
        if (g_gpu.any_post_submit_pending.load(std::memory_order_acquire))
            StampPendingPostSubmitFencesLocked(dev, 0);
    }
    ReapRetiredGpuObjectsOnPresentLocked(queue, dev, native_eof_tick);

    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - g_gpu.start_time).count());
    if (g_gpu.rate_window_start_ms == 0) {
        g_gpu.rate_window_start_ms = now_ms;
    } else if (now_ms > g_gpu.rate_window_start_ms && (now_ms - g_gpu.rate_window_start_ms) >= 250) {
        const double sec = static_cast<double>(now_ms - g_gpu.rate_window_start_ms) * 0.001;
        const uint32_t bc = g_gpu.boost_count_win.exchange(0, std::memory_order_relaxed);
        const uint32_t pc = g_gpu.present_count_win.exchange(0, std::memory_order_relaxed);
        g_gpu.ui_boosts_per_sec.store(static_cast<float>(static_cast<double>(bc) / sec), std::memory_order_release);
        g_gpu.ui_presents_per_sec.store(static_cast<float>(static_cast<double>(pc) / sec), std::memory_order_release);
        g_gpu.rate_window_start_ms = now_ms;
    }

    if (g_gpu.ts_heap.handle && g_gpu.ts_readback.handle && dev && queue) {
        uint64_t fallback_freq = 0;
        for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
            if (!g_gpu.ts_in_flight[s] || g_gpu.ts_fence_val[s] == 0 || g_gpu.ts_needs_post_signal[s])
                continue;
            if (!IsQueueFenceCompletedLocked(dev, g_gpu.ts_fence_token[s], g_gpu.ts_fence_val[s]))
                continue;
            uint64_t freq = 0;
            if (QueueFenceState *qf = FindQueueFenceByTokenLocked(g_gpu.ts_fence_token[s])) {
                if (qf->ts_freq == 0 && qf->api_queue)
                    qf->ts_freq = qf->api_queue->get_timestamp_frequency();
                freq = qf->ts_freq;
            }
            if (freq == 0) {
                if (fallback_freq == 0)
                    fallback_freq = queue->get_timestamp_frequency();
                freq = fallback_freq;
            }
            void *ptr = nullptr;
            if (freq > 0 && dev->map_buffer_region(
                    g_gpu.ts_readback,
                    static_cast<uint64_t>(s) * 2ull * sizeof(uint64_t),
                    2ull * sizeof(uint64_t),
                    map_access::read_only, &ptr) && ptr) {
                const uint64_t *ts = static_cast<const uint64_t *>(ptr);
                if (ts[1] >= ts[0]) {
                    const float cur_ms = static_cast<float>(
                        static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(freq));
                    const float prev_ms = g_gpu.ui_gpu_pass_ms.load(std::memory_order_relaxed);
                    const float smoothed = (prev_ms < 0.0f) ? cur_ms : (prev_ms * 0.75f + cur_ms * 0.25f);
                    g_gpu.ui_gpu_pass_ms.store(smoothed, std::memory_order_release);
                }
                dev->unmap_buffer_region(g_gpu.ts_readback);
            }
            g_gpu.ts_in_flight[s] = false;
            g_gpu.ts_fence_token[s] = 0;
            g_gpu.ts_fence_val[s] = 0;
            g_gpu.ts_needs_post_signal[s] = false;
        }
    }
}

void OnPresent(command_queue *queue, swapchain *sc, const rect *, const rect *, uint32_t, const rect *) {
    if (!queue || !sc) return;
    if (!IsPrimarySwapchain(sc)) return;
    if (g_primary_swapchain.load(std::memory_order_acquire) == nullptr) {
        if (!IsSwapchainBigEnough(sc))
            return;
        swapchain *expected_sc = nullptr;
        g_primary_swapchain.compare_exchange_strong(expected_sc, sc, std::memory_order_acq_rel);
        if (void *sc_hwnd = sc->get_hwnd()) {
            void *expected_hwnd = nullptr;
            g_main_hwnd.compare_exchange_strong(expected_hwnd, sc_hwnd, std::memory_order_acq_rel);
        }
    }

    g_queue.store(queue, std::memory_order_release);
    UpdateSwapchainMetadata(sc);
    g_gpu.present_count_win.fetch_add(1, std::memory_order_relaxed);

    device *dev = sc->get_device();
    if (dev) {
        const device_api api = dev->get_api();
        if (api == device_api::d3d12 || api == device_api::d3d11) {
            device *expected_dev = nullptr;
            g_primary_device.compare_exchange_strong(expected_dev, dev, std::memory_order_acq_rel);
        }
        ReleaseIdleResolutionTexturesIfNeeded(dev);
    }
    const bool is_d3d12 = IsD3D12Device(dev);
    g_is_d3d12_fast.store(is_d3d12, std::memory_order_release);
    int bb_eff_mode = 2;
    {
        const format bb_fmt = static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire));
        const int cfg_hdr_mode = g_hdr_input_mode_fast.load(std::memory_order_acquire);
        bb_eff_mode = IsSwapchainHdrFormat(bb_fmt)
            ? ResolveEffectiveInputMode(bb_fmt, cfg_hdr_mode)
            : 2;
        g_gpu.last_effective_mode.store(bb_eff_mode, std::memory_order_release);
    }
    const resource backbuffer = sc->get_current_back_buffer();
    const bool diag_on = IsDiagLogActive();
    const int hook_timing = g_hook_timing_fast.load(std::memory_order_acquire);
    const bool enhanced_barriers = g_enhanced_barriers_detected.load(std::memory_order_acquire);
    const bool addon_active_now = g_addon_active_fast.load(std::memory_order_acquire);
    bool use_standard = false;
    bool was_prefg = false;
    bool native_eof_tick = true;
    bool evicted_clean_shot = false;
    uint32_t diag_promoted_n = 0;
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        if (!is_d3d12 || hook_timing != 0 || enhanced_barriers || !addon_active_now) {
            // Do NOT advance Pre-FG fallback/cadence counters while Boost is OFF or in Standard mode,
            // preserving locked_ring & learned_handoffs_per_frame for instant re-enable.
            use_standard = addon_active_now && (!is_d3d12 || hook_timing != 0 || enhanced_barriers);
            was_prefg = false;
            g_det.allow_standard_fallback = use_standard;
            g_gpu.running_prefg.store(false, std::memory_order_release);
            if (!g_det.boosted_resources.empty() || !g_det.ring_slots.empty() ||
                !g_det.boosted_backbuffers.empty()) {
                g_det.boosted_resources.clear();
                g_det.RefreshBoostedFastLocked();
                g_det.boosted_backbuffers.clear();
                g_det.has_boosted_backbuffers.store(false, std::memory_order_relaxed);
                g_det.ResetMultiHandoffLocked(true);
            }
            evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
            native_eof_tick = true;
        } else {
            const auto adv = g_det.AdvanceOnPresentLocked(
                is_d3d12 || g_det.seen_execute_cmd_list,
                hook_timing,
                GetSteadyNowMs(),
                diag_on,
                "FO32U2P_EOTF_PreFG",
                backbuffer.handle);
            evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
            diag_promoted_n = adv.promoted_handoffs_n;

            if (adv.should_fallback_standard) {
                g_det.allow_standard_fallback = true;
                g_gpu.running_prefg.store(false, std::memory_order_release);
                use_standard = true;
            } else if (adv.catchup_boost_this_present) {
                use_standard = true;
                was_prefg = false;
            } else {
                was_prefg = g_gpu.running_prefg.load(std::memory_order_acquire);
            }

            const bool prefg_active_ring = !use_standard && !g_det.locked_ring.empty();
            native_eof_tick = !prefg_active_ring || adv.native_eof_observed;
        }
    }
    if (evicted_clean_shot)
        g_shot_ctrl.ReleaseCleanSlotClaim();
    if (diag_on && diag_promoted_n != 0) {
        char msg[192] = {};
        std::snprintf(msg, sizeof(msg),
            "FO32U2P_EOTF_PreFG [diag]: Learned multi-handoff count=%u per native frame",
            diag_promoted_n);
        reshade::log::message(reshade::log::level::info, msg);
    }

    if (!backbuffer.handle || !dev) return;

    {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        PollTelemetryOnPresentLocked(queue, dev, native_eof_tick);
    }

    // Mandatory Fix #1: Deferred Clean-Frame Screenshot Capture (Pre-FG & 2x/3x/4x MFG)
    // Detect KeyScreenshot on Present P_a BEFORE runtime::on_present() runs so we can suppress
    // ReShade's immediate boosted P_b capture and save an untouched native frame on P_clean.
    effect_runtime *rt = g_runtime.load(std::memory_order_acquire);
    bool armed_this_present = false;
    bool excl_shot = true;
    bool show_osd_now = false;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        excl_shot = g_cfg.exclude_from_screenshots;
        show_osd_now = g_cfg.show_osd;
    }
    const bool shot_intercept_needed = addon_active_now && excl_shot && (bb_eff_mode < 2 || show_osd_now);
    if (rt && g_shot_ctrl.CanArmNewCapture() && shot_intercept_needed) {
        if (g_shot_ctrl.IsHotkeyPressedCached(rt)) {
            armed_this_present = true;
            if (was_prefg && !use_standard) {
                {
                    std::lock_guard<std::mutex> glock(g_gpu.mutex);
                    g_gpu.io.slot_valid[0] = false;
                    g_gpu.io.slot_valid[1] = false;
                    g_gpu.io.slot_needs_post_signal[0] = false;
                    g_gpu.io.slot_needs_post_signal[1] = false;
                    g_gpu.io.last_captured_slot = -1;
                    UpdateAnyPostSubmitPendingLocked();
                }
                g_shot_ctrl.ArmDeferred(OnSuppressScreenshotOverlay);
            } else {
                g_shot_ctrl.ArmImmediateStandardChecked(OnSuppressScreenshotOverlay);
            }
        }
    } else if (rt && g_shot_ctrl.IsWaitingForClean() && shot_intercept_needed) {
        if (g_shot_ctrl.IsHotkeyPressedCached(rt))
            g_shot_ctrl.SuppressDuplicatePressPa(OnSuppressScreenshotOverlay);
    }

    auto find_clean_slot_locked = [&](const resource_desc &bb_desc, command_queue *target_q) -> int {
        const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
        if (g_gpu.io.width != bb_desc.texture.width ||
            g_gpu.io.height != bb_desc.texture.height ||
            g_gpu.io.fmt != bb_norm)
            return -1;
        const int newest = g_gpu.io.last_captured_slot;
        if (newest != 0 && newest != 1)
            return -1;
        uint64_t target_tok = 0;
        if (target_q && is_d3d12) {
            if (QueueFenceState *tqf = GetOrCreateQueueFenceLocked(dev, target_q))
                target_tok = tqf->token;
        }
        auto slot_ready = [&](int s) -> bool {
            if (!g_gpu.io.slot_valid[s])
                return false;
            const uint64_t stok = g_gpu.io.slot_fence_token[s];
            if (!is_d3d12 || stok == 0 || (target_tok != 0 && stok == target_tok))
                return true;
            if (g_gpu.io.slot_needs_post_signal[s])
                StampPendingPostSubmitFencesLocked(dev, stok);
            if (g_gpu.io.slot_needs_post_signal[s])
                return false;
            return IsQueueFenceCompletedLocked(dev, stok, g_gpu.io.slot_fence_val[s]);
        };
        const int older = newest ^ 1;
        if (slot_ready(newest))
            return newest;
        if (slot_ready(older))
            return older;
        return -1;
    };

    auto run_inverse_strip = [&](command_queue *target_q, const resource_desc &bb_desc, const AddonConfig &cfg_snap) -> bool {
        if (!cfg_snap.enable_eotf_boost)
            return false;
        const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
        if (bb_desc.type != resource_type::texture_2d ||
            bb_desc.texture.width == 0 || bb_desc.texture.height == 0 ||
            !IsSwapchainHdrFormat(bb_norm))
            return false;
        const int eff_mode = ResolveEffectiveInputMode(bb_desc.texture.format, cfg_snap.hdr_input_mode);
        if (eff_mode >= 2)
            return false;
        command_list *imm = target_q ? target_q->get_immediate_command_list() : nullptr;
        if (!imm)
            return false;

        {
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            if (!g_gpu.st_inv_shot.pipe.handle ||
                !g_gpu.tex_apl.res.handle ||
                !g_gpu.tex_boost_params.res.handle ||
                !g_gpu.tex_pq_frame_nits.res.handle)
                return false;
            if (is_d3d12 && !IsForeignWriterIdleForImmediateLocked(dev, target_q))
                return false;

            // [W4-5 / W2-5] Dedicated Present-thread-only inv_src / inv_out pair matching bb_norm:
            // works even when io.fmt != bb_norm (e.g. FP16 Pre-FG proxy on PQ swapchain) and never
            // clobbers render-thread io.src[0] / io.out_boost.
            if (!g_gpu.io.inv_src.valid() || !g_gpu.io.inv_out.valid() ||
                g_gpu.io.inv_src.width != bb_desc.texture.width ||
                g_gpu.io.inv_src.height != bb_desc.texture.height ||
                g_gpu.io.inv_src.fmt != bb_norm ||
                g_gpu.io.inv_out.width != bb_desc.texture.width ||
                g_gpu.io.inv_out.height != bb_desc.texture.height ||
                g_gpu.io.inv_out.fmt != bb_norm) {
                RetireTexLocked(dev, g_gpu.io.inv_src, true);
                RetireTexLocked(dev, g_gpu.io.inv_out, true);
                const bool ok_src = CreateTex(
                    dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                    resource_usage::shader_resource | resource_usage::copy_dest | resource_usage::copy_source,
                    resource_usage::shader_resource, true, false, g_gpu.io.inv_src, "FO32_InvSrc");
                const bool ok_out = ok_src && CreateTex(
                    dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                    resource_usage::unordered_access | resource_usage::copy_source,
                    resource_usage::unordered_access, false, true, g_gpu.io.inv_out, "FO32_InvOut");
                if (!ok_out) {
                    RetireTexLocked(dev, g_gpu.io.inv_src, true);
                    RetireTexLocked(dev, g_gpu.io.inv_out, true);
                    return false;
                }
            }

            ScopedAddonDispatch dispatch_guard;
            const bool is_d3d11 = !is_d3d12;
            D3D11CSBackup d3d11_save;
            if (is_d3d11)
                d3d11_save.Save(imm);

            const resource in_res[2] = { backbuffer, g_gpu.io.inv_src.res };
            const resource_usage in_old[2] = { resource_usage::present, resource_usage::shader_resource };
            const resource_usage in_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
            EmitD3D12Barriers(imm, 2, in_res, in_old, in_mid);
            imm->copy_resource(backbuffer, g_gpu.io.inv_src.res);
            const resource_usage in_done[2] = { resource_usage::present, resource_usage::shader_resource };
            EmitD3D12Barriers(imm, 2, in_res, in_mid, in_done);

            const resource meta_res[3] = {
                g_gpu.tex_apl.res, g_gpu.tex_boost_params.res, g_gpu.tex_pq_frame_nits.res
            };
            const resource_usage u_uav[3] = {
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access
            };
            const resource_usage u_srv[3] = {
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource
            };
            EmitD3D12Barriers(imm, 3, meta_res, u_uav, u_srv);

            const uint32_t clock_tenth_ms = fo32_runtime::GetMeasurementClockTenthMs();
            const AddonCB cb = BuildAddonCB(bb_desc.texture.width, bb_desc.texture.height,
                                            bb_desc.texture.format, cfg_snap, eff_mode, clock_tenth_ms);
            const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };
            const resource_view srvs[4] = {
                g_gpu.io.inv_src.srv, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv
            };
            const resource_view uavs[1] = { g_gpu.io.inv_out.uav };
            DispatchStage(imm, g_gpu.st_inv_shot, cb, srvs, 4, uavs, 1, smps,
                          (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1,
                          is_d3d11, d3d11_save.ctx);

            EmitD3D12Barriers(imm, 3, meta_res, u_srv, u_uav);

            if (is_d3d11 && d3d11_save.ctx)
                D3D11CSBackup::UnbindAllCS(d3d11_save.ctx);

            const resource out_res[2] = { g_gpu.io.inv_out.res, backbuffer };
            const resource_usage out_old[2] = { resource_usage::unordered_access, resource_usage::present };
            const resource_usage out_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
            EmitD3D12Barriers(imm, 2, out_res, out_old, out_mid);
            imm->copy_resource(g_gpu.io.inv_out.res, backbuffer);
            const resource_usage out_done[2] = { resource_usage::unordered_access, resource_usage::present };
            EmitD3D12Barriers(imm, 2, out_res, out_mid, out_done);

            if (is_d3d11)
                d3d11_save.Restore();
        }
        if (is_d3d12) {
            target_q->flush_immediate_command_list();
            std::lock_guard<std::mutex> glock(g_gpu.mutex);
            uint64_t f_tok = 0;
            uint64_t f_val = 0;
            if (SignalQueueFenceLocked(dev, target_q, f_tok, f_val)) {
                g_gpu.last_writer_queue_token = f_tok;
                g_gpu.last_writer_fence_val   = f_val;
                g_gpu.writer_queue_needs_post_signal = false;
                UpdateAnyPostSubmitPendingLocked();
            }
        }
        return true;
    };

    if (!armed_this_present && g_shot_ctrl.IsWaitingForClean()) {
        if (!rt) {
            g_shot_ctrl.CompleteCapture();
        } else {
            AddonConfig cfg_snap;
            {
                std::lock_guard<std::mutex> lock(g_cfg_mutex);
                cfg_snap = g_cfg;
            }
            const resource_desc bb_desc = dev->get_resource_desc(backbuffer);
            const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
            command_queue *shot_q = rt->get_command_queue() ? rt->get_command_queue() : queue;
            int chosen_slot = -1;
            bool io_fmt_mismatch = false;
            {
                std::lock_guard<std::mutex> glock(g_gpu.mutex);
                chosen_slot = find_clean_slot_locked(bb_desc, shot_q);
                io_fmt_mismatch = (g_gpu.io.fmt != format::unknown && g_gpu.io.fmt != bb_norm);
            }
            const int waited = g_shot_ctrl.wait_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
            const bool timed_out = (waited >= fo32_runtime::DeferredScreenshotController::kMaxWaitPresents);
            const bool no_boost_applied = !shot_intercept_needed;

            if (chosen_slot >= 0 || timed_out || use_standard || io_fmt_mismatch || no_boost_applied) {
                const bool any_fx = fo32_runtime::HasActiveFxTechniques(rt);
                const bool save_before = fo32_runtime::ReadReShadeScreenshotBool(rt, "SaveBeforeShot", false);
                const bool save_overlay = fo32_runtime::ReadReShadeScreenshotBool(rt, "SaveOverlayShot", false);
                const bool want_overlay = save_overlay && g_shot_ctrl.overlay_open.load(std::memory_order_acquire);
                bool backed_up_boosted = false;
                bool backed_up_inv_src = false;

                if (chosen_slot >= 0 && !no_boost_applied) {
                    bool need_flush = false;
                    {
                        std::lock_guard<std::mutex> glock(g_gpu.mutex);
                        if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                            ScopedAddonDispatch dispatch_guard;
                            // Isolate boosted backup in a Present-thread-only texture so render-thread OnBarrier
                            // can never clobber it, and never overwrite cur_bb after draw_gui() when want_overlay.
                            bool can_backup = !any_fx && !want_overlay;
                            if (can_backup &&
                                (!g_gpu.io.shot_backup.valid() ||
                                 g_gpu.io.shot_backup.width != bb_desc.texture.width ||
                                 g_gpu.io.shot_backup.height != bb_desc.texture.height ||
                                 g_gpu.io.shot_backup.fmt != bb_norm)) {
                                RetireTexLocked(dev, g_gpu.io.shot_backup, true);
                                can_backup = CreateTex(
                                    dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                                    resource_usage::copy_dest | resource_usage::copy_source,
                                    resource_usage::copy_source, false, false,
                                    g_gpu.io.shot_backup, "FO32_ShotBackup");
                            }
                            if (can_backup && g_gpu.io.shot_backup.valid()) {
                                EmitD3D12BarrierPair(imm,
                                    backbuffer, resource_usage::present, resource_usage::copy_source,
                                    g_gpu.io.shot_backup.res, resource_usage::copy_source, resource_usage::copy_dest);
                                imm->copy_resource(backbuffer, g_gpu.io.shot_backup.res);
                                const resource b_res[3] = {
                                    backbuffer, g_gpu.io.shot_backup.res, g_gpu.io.src[chosen_slot].res
                                };
                                const resource_usage b_old[3] = {
                                    resource_usage::copy_source, resource_usage::copy_dest, resource_usage::shader_resource
                                };
                                const resource_usage b_new[3] = {
                                    resource_usage::copy_dest, resource_usage::copy_source, resource_usage::copy_source
                                };
                                EmitD3D12Barriers(imm, 3, b_res, b_old, b_new);
                                backed_up_boosted = true;
                            } else {
                                EmitD3D12BarrierPair(imm,
                                    g_gpu.io.src[chosen_slot].res, resource_usage::shader_resource, resource_usage::copy_source,
                                    backbuffer, resource_usage::present, resource_usage::copy_dest);
                            }
                            imm->copy_resource(g_gpu.io.src[chosen_slot].res, backbuffer);
                            EmitD3D12BarrierPair(imm,
                                g_gpu.io.src[chosen_slot].res, resource_usage::copy_source, resource_usage::shader_resource,
                                backbuffer, resource_usage::copy_dest, resource_usage::present);
                            need_flush = is_d3d12;
                        }
                    }
                    if (need_flush) {
                        shot_q->flush_immediate_command_list();
                        std::lock_guard<std::mutex> glock(g_gpu.mutex);
                        uint64_t f_tok = 0;
                        uint64_t f_val = 0;
                        if (SignalQueueFenceLocked(dev, shot_q, f_tok, f_val)) {
                            g_gpu.io.slot_reader_token[chosen_slot] = f_tok;
                            g_gpu.io.slot_reader_val[chosen_slot]   = f_val;
                        }
                        g_gpu.io.slot_valid[0] = false;
                        g_gpu.io.slot_valid[1] = false;
                        g_gpu.io.slot_needs_post_signal[0] = false;
                        g_gpu.io.slot_needs_post_signal[1] = false;
                        g_gpu.io.last_captured_slot = -1;
                        UpdateAnyPostSubmitPendingLocked();
                    } else {
                        std::lock_guard<std::mutex> glock(g_gpu.mutex);
                        g_gpu.io.slot_valid[0] = false;
                        g_gpu.io.slot_valid[1] = false;
                        g_gpu.io.slot_needs_post_signal[0] = false;
                        g_gpu.io.slot_needs_post_signal[1] = false;
                        g_gpu.io.last_captured_slot = -1;
                        UpdateAnyPostSubmitPendingLocked();
                    }
                } else if (!use_standard && !no_boost_applied) {
                    const bool inv_ok = run_inverse_strip(shot_q, bb_desc, cfg_snap);
                    if (!inv_ok && !timed_out)
                        return;
                    if (inv_ok && !any_fx && !want_overlay)
                        backed_up_inv_src = true;
                }

                g_shot_ctrl.BeginShotSequence(rt);
                if (want_overlay)
                    g_shot_ctrl.SetHideCursorOnNextOverlay(true, OnSuppressScreenshotOverlay);
                char post_buf[48] = {};
                if (!any_fx) {
                    {
                        ScopedAddonDispatch dispatch_guard;
                        rt->save_screenshot(g_shot_ctrl.FormatDeferredPostfix(nullptr, post_buf, sizeof(post_buf)));
                    }
                    if (want_overlay) {
                        g_shot_ctrl.pending_overlay_shot.store(true, std::memory_order_release);
                    } else if (backed_up_boosted) {
                        bool need_flush = false;
                        {
                            std::lock_guard<std::mutex> glock(g_gpu.mutex);
                            if (g_gpu.io.shot_backup.valid() &&
                                g_gpu.io.shot_backup.width == bb_desc.texture.width &&
                                g_gpu.io.shot_backup.height == bb_desc.texture.height &&
                                g_gpu.io.shot_backup.fmt == bb_norm) {
                                if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                                    ScopedAddonDispatch dispatch_guard;
                                    EmitD3D12Barrier(imm, backbuffer, resource_usage::present, resource_usage::copy_dest);
                                    imm->copy_resource(g_gpu.io.shot_backup.res, backbuffer);
                                    EmitD3D12Barrier(imm, backbuffer, resource_usage::copy_dest, resource_usage::present);
                                    need_flush = is_d3d12;
                                }
                            }
                        }
                        if (need_flush)
                            shot_q->flush_immediate_command_list();
                    } else if (backed_up_inv_src) {
                        bool need_flush = false;
                        {
                            std::lock_guard<std::mutex> glock(g_gpu.mutex);
                            if (g_gpu.io.inv_src.valid() &&
                                g_gpu.io.inv_src.width == bb_desc.texture.width &&
                                g_gpu.io.inv_src.height == bb_desc.texture.height &&
                                g_gpu.io.inv_src.fmt == bb_norm) {
                                if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                                    ScopedAddonDispatch dispatch_guard;
                                    EmitD3D12BarrierPair(imm,
                                        g_gpu.io.inv_src.res, resource_usage::shader_resource, resource_usage::copy_source,
                                        backbuffer, resource_usage::present, resource_usage::copy_dest);
                                    imm->copy_resource(g_gpu.io.inv_src.res, backbuffer);
                                    EmitD3D12BarrierPair(imm,
                                        g_gpu.io.inv_src.res, resource_usage::copy_source, resource_usage::shader_resource,
                                        backbuffer, resource_usage::copy_dest, resource_usage::present);
                                    need_flush = is_d3d12;
                                }
                            }
                        }
                        if (need_flush)
                            shot_q->flush_immediate_command_list();
                    }
                } else {
                    g_shot_ctrl.pending_before_fx_shot.store(save_before, std::memory_order_release);
                    g_shot_ctrl.pending_after_fx_save_before.store(save_before, std::memory_order_release);
                    g_shot_ctrl.pending_after_fx_shot.store(true, std::memory_order_release);
                    g_shot_ctrl.pending_overlay_shot.store(want_overlay, std::memory_order_release);
                }
                g_shot_ctrl.CompleteCapture();
                return;
            }
            // Still waiting on a generated FG frame: leave backbuffer untouched (0 flicker) and do not save yet.
        }
    } else if (!armed_this_present && g_shot_ctrl.IsImmediateFallback()) {
        g_shot_ctrl.active_this_present_pb.store(true, std::memory_order_release);

        if (was_prefg && shot_intercept_needed) {
            AddonConfig cfg_snap;
            {
                std::lock_guard<std::mutex> lock(g_cfg_mutex);
                cfg_snap = g_cfg;
            }
            const resource_desc bb_desc = dev->get_resource_desc(backbuffer);
            int chosen_slot = -1;
            bool need_flush = false;
            {
                std::lock_guard<std::mutex> glock(g_gpu.mutex);
                chosen_slot = find_clean_slot_locked(bb_desc, queue);
                if (chosen_slot >= 0) {
                    if (command_list *imm = queue->get_immediate_command_list()) {
                        ScopedAddonDispatch dispatch_guard;
                        EmitD3D12BarrierPair(imm,
                            g_gpu.io.src[chosen_slot].res, resource_usage::shader_resource, resource_usage::copy_source,
                            backbuffer, resource_usage::present, resource_usage::copy_dest);
                        imm->copy_resource(g_gpu.io.src[chosen_slot].res, backbuffer);
                        EmitD3D12BarrierPair(imm,
                            g_gpu.io.src[chosen_slot].res, resource_usage::copy_source, resource_usage::shader_resource,
                            backbuffer, resource_usage::copy_dest, resource_usage::present);
                        need_flush = is_d3d12;
                    }
                }
            }
            if (need_flush) {
                queue->flush_immediate_command_list();
                std::lock_guard<std::mutex> glock(g_gpu.mutex);
                uint64_t f_tok = 0;
                uint64_t f_val = 0;
                if (SignalQueueFenceLocked(dev, queue, f_tok, f_val)) {
                    g_gpu.io.slot_reader_token[chosen_slot] = f_tok;
                    g_gpu.io.slot_reader_val[chosen_slot]   = f_val;
                }
            } else if (chosen_slot < 0) {
                run_inverse_strip(queue, bb_desc, cfg_snap);
            }
        }
        return; // Skip Standard boost on Present P_b too
    }

    if (use_standard && addon_active_now) {
        command_list *imm = queue->get_immediate_command_list();
        if (imm) {
            if (RunBoostOnTarget(imm, backbuffer, resource_usage::present, true, queue, false)) {
                int imm_src = -1;
                int imm_ts  = -1;
                bool imm_gpu_write = false;
                {
                    std::lock_guard<std::mutex> glock(g_gpu.mutex);
                    imm_src       = g_gpu.last_imm_src_slot;
                    imm_ts        = g_gpu.last_imm_ts_slot;
                    imm_gpu_write = g_gpu.last_imm_gpu_write;
                    g_gpu.last_imm_src_slot  = -1;
                    g_gpu.last_imm_ts_slot   = -1;
                    g_gpu.last_imm_gpu_write = false;
                }
                const bool need_dx11_flush = (!is_d3d12) &&
                    (imm_ts >= 0 || (imm_src >= 0 && g_shot_ctrl.IsCaptureActive()));
                if (is_d3d12 || need_dx11_flush) {
                    {
                        ScopedAddonDispatch dispatch_guard;
                        queue->flush_immediate_command_list();
                    }
                    if (is_d3d12 ? (imm_gpu_write || imm_src >= 0 || imm_ts >= 0) : need_dx11_flush) {
                        std::lock_guard<std::mutex> glock(g_gpu.mutex);
                        uint64_t f_tok = 0;
                        uint64_t f_val = 0;
                        if (SignalQueueFenceLocked(dev, queue, f_tok, f_val)) {
                            if (is_d3d12 && imm_gpu_write) {
                                g_gpu.last_writer_queue_token = f_tok;
                                g_gpu.last_writer_fence_val   = f_val;
                                g_gpu.writer_queue_needs_post_signal = false;
                            }
                            if (imm_src >= 0 && imm_src < 2) {
                                g_gpu.io.slot_fence_token[imm_src]       = f_tok;
                                g_gpu.io.slot_fence_val[imm_src]         = f_val;
                                g_gpu.io.slot_needs_post_signal[imm_src] = false;
                            }
                            UpdateAnyPostSubmitPendingLocked();
                            if (imm_ts >= 0 && imm_ts < static_cast<int>(GpuState::kTsSlots)) {
                                g_gpu.ts_fence_token[imm_ts] = f_tok;
                                g_gpu.ts_fence_val[imm_ts]   = f_val;
                                g_gpu.ts_needs_post_signal[imm_ts] = false;
                            }
                        } else {
                            if (is_d3d12 && imm_src >= 0 && imm_src < 2)
                                g_gpu.io.slot_valid[imm_src] = false;
                            if (imm_ts >= 0 && imm_ts < static_cast<int>(GpuState::kTsSlots)) {
                                g_gpu.ts_in_flight[imm_ts]   = false;
                                g_gpu.ts_fence_token[imm_ts] = 0;
                                g_gpu.ts_fence_val[imm_ts]   = 0;
                                g_gpu.ts_needs_post_signal[imm_ts] = false;
                            }
                        }
                    }
                }
            }
        }
    }
}

void OnTrackOverlayTextInput(effect_runtime *runtime) {
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire); primary_rt && runtime != primary_rt)
        return;
    const bool typing = ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive();
    g_overlay_text_input_active.store(typing, std::memory_order_release);
}

void SetOverlayTextTrackerRegistered(bool want) {
    if (want) {
        if (!g_overlay_text_tracker_registered.exchange(true, std::memory_order_acq_rel))
            reshade::register_event<reshade::addon_event::reshade_overlay>(OnTrackOverlayTextInput);
    } else {
        if (g_overlay_text_tracker_registered.exchange(false, std::memory_order_acq_rel))
            reshade::unregister_event<reshade::addon_event::reshade_overlay>(OnTrackOverlayTextInput);
        g_overlay_text_input_active.store(false, std::memory_order_release);
    }
}

void OnSuppressScreenshotOverlay(effect_runtime *runtime) {
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return;
    }
    g_shot_ctrl.OnOverlayTick();
}

bool OnReShadeOpenOverlay(effect_runtime *runtime, bool open, input_source) {
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return false;
    }
    g_overlay_open.store(open, std::memory_order_release);
    g_shot_ctrl.overlay_open.store(open, std::memory_order_release);
    if (!open) {
        g_overlay_text_input_active.store(false, std::memory_order_release);
        g_shot_ctrl.InvalidateHotkeyCache();
        fo32_runtime::WakeAsyncIniSaverImmediate();
    }
    return false;
}

void OnReShadeBeginEffects(effect_runtime *runtime, command_list *cmd_list, resource_view rtv, resource_view) {
    if (!g_shot_ctrl.pending_before_fx_shot.load(std::memory_order_acquire))
        return;
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return;
    }
    if (!g_shot_ctrl.pending_before_fx_shot.exchange(false, std::memory_order_acq_rel))
        return;

    device *dev = runtime->get_device();
    const resource cur_bb = runtime->get_current_back_buffer();
    const resource rtv_res = (dev && rtv.handle) ? dev->get_resource_from_view(rtv) : resource{ 0 };
    const bool transition_bb = (cmd_list != nullptr && cur_bb.handle != 0 && rtv_res.handle == cur_bb.handle);

    ScopedAddonDispatch dispatch_guard;
    if (transition_bb)
        EmitD3D12Barrier(cmd_list, cur_bb, resource_usage::render_target, resource_usage::present);
    char post_buf[48] = {};
    runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Before", post_buf, sizeof(post_buf)));
    if (transition_bb)
        EmitD3D12Barrier(cmd_list, cur_bb, resource_usage::present, resource_usage::render_target);
}

void OnReShadeFinishEffects(effect_runtime *runtime, command_list *cmd_list, resource_view rtv, resource_view) {
    if (!g_shot_ctrl.pending_after_fx_shot.load(std::memory_order_acquire))
        return;
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return;
    }
    if (!g_shot_ctrl.pending_after_fx_shot.exchange(false, std::memory_order_acq_rel))
        return;

    device *dev = runtime->get_device();
    const resource cur_bb = runtime->get_current_back_buffer();
    const resource rtv_res = (dev && rtv.handle) ? dev->get_resource_from_view(rtv) : resource{ 0 };
    const bool transition_bb = (cmd_list != nullptr && cur_bb.handle != 0 && rtv_res.handle == cur_bb.handle);
    const bool save_before = g_shot_ctrl.pending_after_fx_save_before.exchange(false, std::memory_order_acq_rel);

    ScopedAddonDispatch dispatch_guard;
    if (transition_bb)
        EmitD3D12Barrier(cmd_list, cur_bb, resource_usage::render_target, resource_usage::present);
    char post_buf[48] = {};
    runtime->save_screenshot(
        g_shot_ctrl.FormatDeferredPostfix(save_before ? "After" : nullptr, post_buf, sizeof(post_buf)));
    if (transition_bb)
        EmitD3D12Barrier(cmd_list, cur_bb, resource_usage::present, resource_usage::render_target);
}

void OnReShadePresent(effect_runtime *runtime) {
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return;
    }

    SetOverlayTextTrackerRegistered(g_overlay_open.load(std::memory_order_acquire));

    // Safety net if ReShade skipped render_effects (e.g. while effects were reloading);
    // suppress Before/After fallback when overlay is open so overlay UI never bakes into Before/After.
    const bool overlay_is_open = g_shot_ctrl.overlay_open.load(std::memory_order_acquire);
    if (g_shot_ctrl.pending_before_fx_shot.exchange(false, std::memory_order_acq_rel) && !overlay_is_open) {
        char post_buf[48] = {};
        ScopedAddonDispatch dispatch_guard;
        runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Before", post_buf, sizeof(post_buf)));
    }
    if (g_shot_ctrl.pending_after_fx_shot.exchange(false, std::memory_order_acq_rel)) {
        const bool save_before = g_shot_ctrl.pending_after_fx_save_before.exchange(false, std::memory_order_acq_rel);
        if (!overlay_is_open) {
            char post_buf[48] = {};
            ScopedAddonDispatch dispatch_guard;
            runtime->save_screenshot(
                g_shot_ctrl.FormatDeferredPostfix(save_before ? "After" : nullptr, post_buf, sizeof(post_buf)));
        }
    }

    if (g_shot_ctrl.pending_overlay_shot.exchange(false, std::memory_order_acq_rel)) {
        char post_buf[48] = {};
        ScopedAddonDispatch dispatch_guard;
        runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Overlay", post_buf, sizeof(post_buf)));
    }

    g_shot_ctrl.OnReShadePresentEnd(OnSuppressScreenshotOverlay);

    // Allocation-free preset path change check OUTSIDE g_cfg_mutex so preset flush/reconcile never stalls render threads
    std::string loaded_path_copy;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        loaded_path_copy = g_loaded_preset_path;
    }
    if (fo32_runtime::HasPresetPathChanged(runtime, loaded_path_copy))
        LoadSettings(runtime);

    // Echo-deduplicated dual-edge hotkey check
    {
        int hk_eotf = 0;
        {
            std::lock_guard<std::mutex> lock(g_cfg_mutex);
            hk_eotf = g_cfg.hotkey_eotf;
        }
        const bool ov_open = g_overlay_open.load(std::memory_order_acquire);
        const bool suppress_input = ov_open && g_overlay_text_input_active.load(std::memory_order_acquire);
        if (fo32_runtime::HotkeyEdgeTracker::SteadyNowMs() < g_hotkey_active_until_ms.load(std::memory_order_acquire)) {
            g_hk_eotf_tracker.Sync(runtime, hk_eotf, ov_open);
        } else if (g_hk_eotf_tracker.Poll(runtime, hk_eotf, ov_open, suppress_input)) {
            PendingSettingsSave save_job{};
            bool next_enabled = false;
            {
                std::lock_guard<std::mutex> lock(g_cfg_mutex);
                const AddonConfig prev_cfg = g_cfg;
                g_cfg.enable_eotf_boost = !g_cfg.enable_eotf_boost;
                next_enabled = g_cfg.enable_eotf_boost;
                save_job = PrepareSaveSettingsLocked(runtime, prev_cfg);
            }
            if (IsDiagLogActive()) {
                char msg[160] = {};
                std::snprintf(msg, sizeof(msg),
                    "FO32U2P_EOTF_PreFG [diag]: Hotkey toggled EOTF=%d (vk=%d overlay=%d)",
                    next_enabled ? 1 : 0, hk_eotf, ov_open ? 1 : 0);
                reshade::log::message(reshade::log::level::info, msg);
            }
            DispatchPendingSettingsSave(std::move(save_job), /*coalesce_drag=*/false);
        }
    }
}

// ============================================================================
// 9. Plain-English ImGui Overlay UI (Rules 8 & 9 + Fix #3)
// ============================================================================

void HelpTooltip(const char *text) {
    const char *loc = Tr(text);
    if (!loc || !loc[0]) return;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(loc);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

float ComputeSliderWidth(const char *label) {
    const ImGuiStyle &st = ImGui::GetStyle();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float btn_sz = ImGui::GetFrameHeight();
    float w = (avail - btn_sz - st.ItemSpacing.x) * 0.54f;
    if (label && label[0]) {
        const float label_w = ImGui::CalcTextSize(label, nullptr, true).x;
        if (label_w > 0.0f) {
            const float max_for_label = avail - btn_sz - st.ItemSpacing.x - st.ItemInnerSpacing.x - label_w - 4.0f;
            if (max_for_label < w)
                w = max_for_label;
        }
    }
    return (std::max)(110.0f, w);
}

bool ResetIconButton(const char *id, bool is_modified) {
    ImGui::SameLine();
    ImGui::PushID(id);
    const bool is_default = !is_modified;
    const float size = ImGui::GetFrameHeight();
    ImGui::BeginDisabled(is_default);
    const bool clicked = ImGui::InvisibleButton("##reset_circle", ImVec2(size, size));
    const ImVec2 p0 = ImGui::GetItemRectMin();
    const ImVec2 p1 = ImGui::GetItemRectMax();
    const bool hovered = !is_default && ImGui::IsItemHovered();
    const bool active = !is_default && ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImU32 bg_col = ImGui::GetColorU32(
        active ? ImGuiCol_ButtonActive : (hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Button),
        is_default ? 0.35f : 1.0f);
    const ImU32 fg_col = ImGui::GetColorU32(ImGuiCol_Text, is_default ? 0.38f : 0.92f);
    dl->AddRectFilled(p0, p1, bg_col, size * 0.5f, 0);

    const ImVec2 center((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    const float r = size * 0.27f;
    const float thick = (std::max)(1.6f, size * 0.11f);
    constexpr int kSegs = 14;
    constexpr float a_start = 2.35619449f;
    constexpr float a_end = -2.35619449f;
    ImVec2 pts[kSegs + 1];
    for (int i = 0; i <= kSegs; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kSegs);
        const float a = a_start + (a_end - a_start) * t;
        pts[i] = ImVec2(center.x + std::cos(a) * r, center.y + std::sin(a) * r);
    }
    for (int i = 0; i < kSegs; ++i)
        dl->AddLine(pts[i], pts[i + 1], fg_col, thick);

    const ImVec2 tip_base = pts[kSegs];
    const float ah = size * 0.17f;
    const ImVec2 dir(-0.70710678f, 0.70710678f);
    const ImVec2 nrm(-dir.y, dir.x);
    dl->AddTriangleFilled(
        ImVec2(tip_base.x + dir.x * (ah * 0.65f), tip_base.y + dir.y * (ah * 0.65f)),
        ImVec2(tip_base.x - dir.x * (ah * 0.45f) + nrm.x * (ah * 0.85f), tip_base.y - dir.y * (ah * 0.45f) + nrm.y * (ah * 0.85f)),
        ImVec2(tip_base.x - dir.x * (ah * 0.45f) - nrm.x * (ah * 0.85f), tip_base.y - dir.y * (ah * 0.45f) - nrm.y * (ah * 0.85f)),
        fg_col);

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(Tr(is_modified ? "Reset this setting back to FO32U2P default" : "Already at default"));
        ImGui::EndTooltip();
    }
    ImGui::PopID();
    return clicked && is_modified;
}

bool SliderFloatWithReset(const char *label, float &val, float def_val, float min_v, float max_v,
                          const char *fmt, const char *tooltip) {
    bool ch = false;
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###val", disp);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ComputeSliderWidth(disp));
    ch |= ImGui::SliderFloat(wlabel, &val, min_v, max_v, fmt);
    HelpTooltip(tooltip);
    if (ResetIconButton("##rst", std::fabs(val - def_val) > 1e-4f)) {
        val = def_val;
        ch = true;
    }
    ImGui::PopID();
    return ch;
}

bool SliderIntWithReset(const char *label, int &val, int def_val, int min_v, int max_v, const char *tooltip) {
    bool ch = false;
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###val", disp);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ComputeSliderWidth(disp));
    ch |= ImGui::SliderInt(wlabel, &val, min_v, max_v);
    HelpTooltip(tooltip);
    if (ResetIconButton("##rst", val != def_val)) {
        val = def_val;
        ch = true;
    }
    ImGui::PopID();
    return ch;
}

bool CheckboxWithReset(const char *label, bool &val, bool def_val, const char *tooltip) {
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###chk", disp);
    ImGui::PushID(label);
    bool ch = ImGui::Checkbox(wlabel, &val);
    HelpTooltip(tooltip);
    if (val != def_val && ResetIconButton("##rst", true)) {
        val = def_val;
        ch = true;
    }
    ImGui::PopID();
    return ch;
}

bool ComboWithReset(const char *label, int &val, int def_val, const char *const items[], int count, const char *tooltip) {
    bool ch = false;
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###cmb", disp);
    const char *loc_items[16] = {};
    const int safe_count = (std::min)(count, 16);
    for (int i = 0; i < safe_count; ++i)
        loc_items[i] = Tr(items[i]);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ComputeSliderWidth(disp));
    ch |= ImGui::Combo(wlabel, &val, loc_items, safe_count);
    HelpTooltip(tooltip);
    if (ResetIconButton("##rst", val != def_val)) {
        val = def_val;
        ch = true;
    }
    ImGui::PopID();
    return ch;
}

int GetLastKeyPressedImGui() {
    struct KeyMapping { ImGuiKey imgui_key; int vk_code; };
    static constexpr auto kMappings = std::to_array<KeyMapping>({
        { ImGuiKey_F1, VK_F1 }, { ImGuiKey_F2, VK_F2 }, { ImGuiKey_F3, VK_F3 }, { ImGuiKey_F4, VK_F4 },
        { ImGuiKey_F5, VK_F5 }, { ImGuiKey_F6, VK_F6 }, { ImGuiKey_F7, VK_F7 }, { ImGuiKey_F8, VK_F8 },
        { ImGuiKey_F9, VK_F9 }, { ImGuiKey_F10, VK_F10 }, { ImGuiKey_F11, VK_F11 }, { ImGuiKey_F12, VK_F12 },
        { ImGuiKey_Insert, VK_INSERT }, { ImGuiKey_Delete, VK_DELETE }, { ImGuiKey_Home, VK_HOME }, { ImGuiKey_End, VK_END },
        { ImGuiKey_PageUp, VK_PRIOR }, { ImGuiKey_PageDown, VK_NEXT },
        { ImGuiKey_LeftArrow, VK_LEFT }, { ImGuiKey_RightArrow, VK_RIGHT }, { ImGuiKey_UpArrow, VK_UP }, { ImGuiKey_DownArrow, VK_DOWN },
        { ImGuiKey_Backspace, VK_BACK }, { ImGuiKey_Space, VK_SPACE }, { ImGuiKey_Enter, VK_RETURN },
        { ImGuiKey_Escape, VK_ESCAPE }, { ImGuiKey_Tab, VK_TAB },
        { ImGuiKey_Pause, VK_PAUSE }, { ImGuiKey_ScrollLock, VK_SCROLL }, { ImGuiKey_PrintScreen, VK_SNAPSHOT },
        { ImGuiKey_Keypad0, VK_NUMPAD0 }, { ImGuiKey_Keypad1, VK_NUMPAD1 }, { ImGuiKey_Keypad2, VK_NUMPAD2 },
        { ImGuiKey_Keypad3, VK_NUMPAD3 }, { ImGuiKey_Keypad4, VK_NUMPAD4 }, { ImGuiKey_Keypad5, VK_NUMPAD5 },
        { ImGuiKey_Keypad6, VK_NUMPAD6 }, { ImGuiKey_Keypad7, VK_NUMPAD7 }, { ImGuiKey_Keypad8, VK_NUMPAD8 },
        { ImGuiKey_Keypad9, VK_NUMPAD9 }, { ImGuiKey_KeypadDecimal, VK_DECIMAL },
        { ImGuiKey_KeypadDivide, VK_DIVIDE }, { ImGuiKey_KeypadMultiply, VK_MULTIPLY },
        { ImGuiKey_KeypadSubtract, VK_SUBTRACT }, { ImGuiKey_KeypadAdd, VK_ADD }, { ImGuiKey_KeypadEnter, VK_RETURN },
        { ImGuiKey_A, 'A' }, { ImGuiKey_B, 'B' }, { ImGuiKey_C, 'C' }, { ImGuiKey_D, 'D' }, { ImGuiKey_E, 'E' },
        { ImGuiKey_F, 'F' }, { ImGuiKey_G, 'G' }, { ImGuiKey_H, 'H' }, { ImGuiKey_I, 'I' }, { ImGuiKey_J, 'J' },
        { ImGuiKey_K, 'K' }, { ImGuiKey_L, 'L' }, { ImGuiKey_M, 'M' }, { ImGuiKey_N, 'N' }, { ImGuiKey_O, 'O' },
        { ImGuiKey_P, 'P' }, { ImGuiKey_Q, 'Q' }, { ImGuiKey_R, 'R' }, { ImGuiKey_S, 'S' }, { ImGuiKey_T, 'T' },
        { ImGuiKey_U, 'U' }, { ImGuiKey_V, 'V' }, { ImGuiKey_W, 'W' }, { ImGuiKey_X, 'X' }, { ImGuiKey_Y, 'Y' },
        { ImGuiKey_Z, 'Z' },
        { ImGuiKey_0, '0' }, { ImGuiKey_1, '1' }, { ImGuiKey_2, '2' }, { ImGuiKey_3, '3' }, { ImGuiKey_4, '4' },
        { ImGuiKey_5, '5' }, { ImGuiKey_6, '6' }, { ImGuiKey_7, '7' }, { ImGuiKey_8, '8' }, { ImGuiKey_9, '9' },
        { ImGuiKey_GraveAccent, VK_OEM_3 }, { ImGuiKey_Minus, VK_OEM_MINUS }, { ImGuiKey_Equal, VK_OEM_PLUS },
        { ImGuiKey_LeftBracket, VK_OEM_4 }, { ImGuiKey_RightBracket, VK_OEM_6 }, { ImGuiKey_Backslash, VK_OEM_5 },
        { ImGuiKey_Semicolon, VK_OEM_1 }, { ImGuiKey_Apostrophe, VK_OEM_7 },
        { ImGuiKey_Comma, VK_OEM_COMMA }, { ImGuiKey_Period, VK_OEM_PERIOD }, { ImGuiKey_Slash, VK_OEM_2 }
    });
    for (const auto &m : kMappings) {
        if (ImGui::IsKeyPressed(m.imgui_key, false))
            return m.vk_code;
    }
    return 0;
}

bool HotkeyPicker(const char *label, int &keycode, const char *tooltip, bool &any_active) {
    bool changed = false;
    const char *disp = Tr(label);
    const char *hint = Tr("Click & press key...");
    const char *listen_txt = Tr("Press any key...");
    ImGui::PushID(label);

    const char *kname = Tr(fo32_runtime::GetKeyName(keycode));
    char buf[96] = {};
    if (kname && kname[0])
        std::snprintf(buf, sizeof(buf), "%s", kname);

    const float pad_w = ImGui::GetStyle().FramePadding.x * 2.0f + 16.0f;
    const float box_w = (std::max)(180.0f,
        (std::max)(ImGui::CalcTextSize(hint).x, ImGui::CalcTextSize(listen_txt).x) + pad_w);
    ImGui::SetNextItemWidth(box_w);
    ImGui::InputTextWithHint("##hk_box", hint, buf, sizeof(buf),
                             ImGuiInputTextFlags_ReadOnly |
                             ImGuiInputTextFlags_NoUndoRedo |
                             ImGuiInputTextFlags_NoHorizontalScroll);
    HelpTooltip(tooltip);

    const bool item_active = ImGui::IsItemActive();
    const bool enter_deact = ImGui::IsItemDeactivated() &&
        (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
    if (item_active) {
        any_active = true;
        ImGui::SetNextFrameWantCaptureKeyboard(true);
        const int vk = GetLastKeyPressedImGui();
        if (vk != 0) {
            if (vk == VK_BACK || vk == VK_DELETE) {
                if (keycode != 0) { keycode = 0; changed = true; }
            } else if (vk != VK_ESCAPE) {
                if (keycode != vk) { keycode = vk; changed = true; }
            }
        }
    } else if (enter_deact) {
        any_active = true;
        if (keycode != VK_RETURN) {
            keycode = VK_RETURN;
            changed = true;
        }
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(disp);
    HelpTooltip(tooltip);

    if (keycode != 0) {
        ImGui::SameLine();
        if (ImGui::SmallButton("X")) {
            keycode = 0;
            changed = true;
        }
        HelpTooltip("Clear this shortcut key.");
    }
    ImGui::PopID();
    return changed;
}

bool IsMainSectionModified(const AddonConfig &c) {
    return c.enable_eotf_boost != kDefaults.enable_eotf_boost ||
           c.boost_mode != kDefaults.boost_mode ||
           c.hook_timing != kDefaults.hook_timing ||
           c.hdr_input_mode != kDefaults.hdr_input_mode ||
           c.exclude_from_screenshots != kDefaults.exclude_from_screenshots ||
           std::fabs(c.max_apl_boost_strength - kDefaults.max_apl_boost_strength) > 1e-4f ||
           std::fabs(c.boost_roll_off - kDefaults.boost_roll_off) > 1e-4f ||
           std::fabs(c.highlight_contrast_strength - kDefaults.highlight_contrast_strength) > 1e-4f ||
           c.enable_shadow_protection != kDefaults.enable_shadow_protection ||
           std::fabs(c.shadow_protect_nits - kDefaults.shadow_protect_nits) > 1e-4f ||
           c.enable_near_black_lift != kDefaults.enable_near_black_lift ||
           std::fabs(c.near_black_lift_nits - kDefaults.near_black_lift_nits) > 1e-4f ||
           c.enable_color_preserve != kDefaults.enable_color_preserve ||
           std::fabs(c.color_preserving_boost_pct - kDefaults.color_preserving_boost_pct) > 1e-4f;
}

void ResetMainSection(AddonConfig &c) {
    c.enable_eotf_boost           = kDefaults.enable_eotf_boost;
    c.boost_mode                  = kDefaults.boost_mode;
    c.hook_timing                 = kDefaults.hook_timing;
    c.hdr_input_mode              = kDefaults.hdr_input_mode;
    c.exclude_from_screenshots    = kDefaults.exclude_from_screenshots;
    c.max_apl_boost_strength      = kDefaults.max_apl_boost_strength;
    c.boost_roll_off              = kDefaults.boost_roll_off;
    c.highlight_contrast_strength = kDefaults.highlight_contrast_strength;
    c.enable_shadow_protection    = kDefaults.enable_shadow_protection;
    c.shadow_protect_nits         = kDefaults.shadow_protect_nits;
    c.enable_near_black_lift      = kDefaults.enable_near_black_lift;
    c.near_black_lift_nits        = kDefaults.near_black_lift_nits;
    c.enable_color_preserve       = kDefaults.enable_color_preserve;
    c.color_preserving_boost_pct  = kDefaults.color_preserving_boost_pct;
}

bool IsPerAplSectionModified(const AddonConfig &c)   { return fo32_runtime::IsEotfPerAplModified(c); }
void ResetPerAplSection(AddonConfig &c)              { fo32_runtime::ResetEotfPerApl(c); }
bool IsSharpenSectionModified(const AddonConfig &c)  { return fo32_runtime::IsEotfSharpenModified(c); }
void ResetSharpenSection(AddonConfig &c)             { fo32_runtime::ResetEotfSharpen(c); }
bool IsToolsSectionModified(const AddonConfig &c)    { return fo32_runtime::IsEotfToolsModified(c); }
void ResetToolsSection(AddonConfig &c)               { fo32_runtime::ResetEotfTools(c); }
bool IsAdvancedSectionModified(const AddonConfig &c) { return fo32_runtime::IsEotfAdvModified(c); }
void ResetAdvancedSection(AddonConfig &c)            { fo32_runtime::ResetEotfAdv(c); }

bool BeginSectionWithReset(const char *title, bool default_open, bool is_mod, bool &out_reset) {
    ImGui::PushID(title);
    const char *disp = Tr(title);
    char hdr_label[256] = {};
    std::snprintf(hdr_label, sizeof(hdr_label), "%s###hdr", disp);
    const ImGuiTreeNodeFlags flags = default_open ? ImGuiTreeNodeFlags_DefaultOpen : 0;
    const bool open = ImGui::CollapsingHeader(hdr_label, flags);
    if (ImGui::BeginPopupContextItem("sec_ctx")) {
        char ctx_label[256] = {};
        std::snprintf(ctx_label, sizeof(ctx_label), Tr("Reset all in '%s' to default"), disp);
        if (ImGui::MenuItem(ctx_label))
            out_reset = true;
        ImGui::EndPopup();
    }
    if (open && is_mod) {
        char btn_label[256] = {};
        std::snprintf(btn_label, sizeof(btn_label), Tr("Reset '%s' to Defaults"), disp);
        if (ImGui::SmallButton(btn_label))
            out_reset = true;
        HelpTooltip("Right-click section header or click here to restore this section to FO32U2P defaults.");
    }
    ImGui::PopID();
    return open;
}

void DrawSettingsOverlay(effect_runtime *runtime) {
    fo32_i18n::DrawLanguageSwitchRow();
    ImGui::Separator();

    AddonConfig cfg{};
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        cfg = g_cfg;
    }
    std::string note;
    {
        std::lock_guard<std::mutex> glock(g_gpu.mutex);
        note = g_gpu.status_note;
    }

    bool changed = false;
    bool any_hotkey_active = false;

    // 1-line plain-English status at top (technical telemetry tucked inside collapsed Advanced)
    const bool prefg = g_gpu.running_prefg.load(std::memory_order_acquire) && (cfg.hook_timing == 0);
    const int eff_mode = g_gpu.last_effective_mode.load(std::memory_order_acquire);
    const bool has_bb = (g_gpu.bb_width.load(std::memory_order_acquire) > 0 &&
                         g_gpu.bb_height.load(std::memory_order_acquire) > 0);
    if (!fo32_runtime::ComputeEotfNeed(cfg)) {
        ImGui::TextUnformatted(Tr("Status: HDR Brightness Boost Off"));
    } else if (!cfg.enable_eotf_boost) {
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.00f, 1.0f),
            "%s", Tr("Status: Active (Sharpening / Tools Only - Boost Off)"));
    } else if (has_bb && eff_mode >= 2) {
        ImGui::TextColored(ImVec4(0.85f, 0.55f, 0.35f, 1.0f),
            "%s", Tr("Status: Inactive (SDR / AutoHDR / Unsupported Format)"));
    } else if (prefg) {
        ImGui::TextColored(ImVec4(0.30f, 1.00f, 0.35f, 1.0f),
            "%s", Tr("Status: Running Before Frame Generation (1x per Native Frame)"));
    } else {
        ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
            "%s", Tr("Status: Running Standard (Per Present — Native 1x / Post-FG)"));
    }
    if (!note.empty()) {
        ImGui::TextColored(ImVec4(1.00f, 0.78f, 0.30f, 1.0f), "%s", Tr(note.c_str()));
    }
    ImGui::Separator();

    bool reset_main = false;
    if (BeginSectionWithReset("Main Brightness Boost", true, IsMainSectionModified(cfg), reset_main)) {
        changed |= CheckboxWithReset("Enable HDR Brightness Boost", cfg.enable_eotf_boost, kDefaults.enable_eotf_boost,
            "Turns automatic HDR scene-brightness recovery on or off.");

        changed |= HotkeyPicker("Toggle Brightness Boost Hotkey", cfg.hotkey_eotf,
            "Click this box and press any key to toggle HDR Brightness Boost in-game (Backspace/Delete clears).",
            any_hotkey_active);

        static const char *kBoostModes[] = {
            "Fast - Best FPS (Skips Highlight Contrast)",
            "Full - Extra Highlight Contrast"
        };
        changed |= ComboWithReset("Boost Quality Mode", cfg.boost_mode, kDefaults.boost_mode, kBoostModes, 2,
            "Full keeps extra local contrast inside bright clouds, fire, and reflections. Fast skips those extra passes for maximum frame rate.");

        static const char *kTimingModes[] = {
            "Automatic (Before Frame Gen)",
            "Force Standard (After Frame Gen)"
        };
        changed |= ComboWithReset("Hook Timing", cfg.hook_timing, kDefaults.hook_timing, kTimingModes, 2,
            "Automatic runs 1x per native frame before DLSS/FSR Frame Generation when supported, falling back to Standard if no proxy backbuffer is detected.");

        static const char *kHdrSignalModes[] = {
            "Automatic",
            "HDR10 (PQ)",
            "Windows Linear HDR (scRGB)"
        };
        changed |= ComboWithReset("HDR Signal Mode", cfg.hdr_input_mode, kDefaults.hdr_input_mode, kHdrSignalModes, 3,
            "Selects how the add-on decodes the HDR signal. Automatic works for most games; choose HDR10 (PQ) or Windows Linear HDR (scRGB) if a mod or wrapper hides the swapchain color space.");

        changed |= CheckboxWithReset("Hide Boost in ReShade Screenshots", cfg.exclude_from_screenshots, kDefaults.exclude_from_screenshots,
            "Leaves brightness boost, sharpening, and overlays out of ReShade screenshots so After captures show clean un-boosted game output.");

        changed |= SliderFloatWithReset("Overall Boost Strength (Master)", cfg.max_apl_boost_strength,
            kDefaults.max_apl_boost_strength, 0.0f, 2.0f, "%.2f",
            "Master brightness boost multiplier (1.00 = recommended balance). Scales the curve below when Fine Tuning is enabled, or acts as a single flat level when Fine Tuning is off.");

        changed |= SliderFloatWithReset("Peak Brightness Limit (Nits)", cfg.boost_roll_off,
            kDefaults.boost_roll_off, 0.0f, fo32_runtime::kMonitorMaxNits, "%.0f",
            "Sets the top brightness (in nits) where added boost gently fades out so bright highlights keep their detail (1000 default).");

        if (cfg.boost_mode != 0) {
            changed |= SliderFloatWithReset("Highlight Contrast Strength (%)", cfg.highlight_contrast_strength,
                kDefaults.highlight_contrast_strength, 0.0f, 150.0f, "%.0f",
                "Controls how much fine detail is brought back inside bright highlights when Boost Quality Mode is set to Full.");
        }

        changed |= CheckboxWithReset("Protect Deep Shadows", cfg.enable_shadow_protection, kDefaults.enable_shadow_protection,
            "Leaves near-black details untouched so pure black stays at 0.000 nits and dark scenes do not look washed out.");

        if (cfg.enable_shadow_protection) {
            changed |= SliderFloatWithReset("Shadow Protection Cutoff (Nits)", cfg.shadow_protect_nits,
                kDefaults.shadow_protect_nits, 0.0f, 15.0f, "%.2f",
                "Shadows darker than this brightness level skip brightness boosting and smoothly blend into boost up to 4x this level.");
        }

        changed |= CheckboxWithReset("Lift Very Dark Shadows", cfg.enable_near_black_lift, kDefaults.enable_near_black_lift,
            "Gently brightens barely-visible shadow detail in overly dark games without raising pure 0.000-nit black.");

        if (cfg.enable_near_black_lift) {
            changed |= SliderFloatWithReset("Dark Shadow Lift Amount", cfg.near_black_lift_nits,
                kDefaults.near_black_lift_nits, 0.0f, 5.0f, "%.2f",
                "How much gentle brightness lift to add to very faint shadows just above pure black.");
        }

        changed |= CheckboxWithReset("Protect Rich Colors in Highlights", cfg.enable_color_preserve, kDefaults.enable_color_preserve,
            "Holds back boost on deeply saturated colors near maximum brightness so reds, oranges, and blues stay vivid instead of washing out.");

        if (cfg.enable_color_preserve) {
            changed |= SliderFloatWithReset("Highlight Color Protection Strength (%)", cfg.color_preserving_boost_pct,
                kDefaults.color_preserving_boost_pct, 0.0f, 100.0f, "%.0f",
                "How strongly vivid highlight colors are protected from washing out (100% = full protection).");
        }
    }
    if (reset_main) { ResetMainSection(cfg); changed = true; }

    bool reset_per_apl = false;
    if (BeginSectionWithReset("Per-Brightness-Level Fine Tuning", false, IsPerAplSectionModified(cfg), reset_per_apl)) {
        changed |= CheckboxWithReset("Use Per-Level Brightness Curve", cfg.enable_per_apl_boost_strength, kDefaults.enable_per_apl_boost_strength,
            "Uses custom boost multipliers for each scene brightness level instead of a single flat multiplier.");
        changed |= SliderFloatWithReset("Boost at 3% Brightness",   cfg.per_apl_03,  kDefaults.per_apl_03,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 3% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 5% Brightness",   cfg.per_apl_05,  kDefaults.per_apl_05,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 5% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 7% Brightness",   cfg.per_apl_07,  kDefaults.per_apl_07,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 7% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 10% Brightness",  cfg.per_apl_10,  kDefaults.per_apl_10,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 10% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 14% Brightness",  cfg.per_apl_14,  kDefaults.per_apl_14,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 14% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 18% Brightness",  cfg.per_apl_18,  kDefaults.per_apl_18,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 18% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 22% Brightness",  cfg.per_apl_22,  kDefaults.per_apl_22,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 22% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 25% Brightness",  cfg.per_apl_25,  kDefaults.per_apl_25,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 25% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 35% Brightness",  cfg.per_apl_35,  kDefaults.per_apl_35,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 35% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 50% Brightness",  cfg.per_apl_50,  kDefaults.per_apl_50,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 50% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 75% Brightness",  cfg.per_apl_75,  kDefaults.per_apl_75,  0.0f, 2.0f, "%.2f", "Multiplies overall boost when about 75% of the screen is bright.");
        changed |= SliderFloatWithReset("Boost at 100% Brightness", cfg.per_apl_100, kDefaults.per_apl_100, 0.0f, 2.0f, "%.2f", "Multiplies overall boost when the screen is bright full-field.");
    }
    if (reset_per_apl) { ResetPerAplSection(cfg); changed = true; }

    bool reset_sharpen = false;
    if (BeginSectionWithReset("Optional HDR Sharpening", false, IsSharpenSectionModified(cfg), reset_sharpen)) {
        changed |= CheckboxWithReset("Enable HDR Image Sharpening", cfg.enable_neural_sharpen, kDefaults.enable_neural_sharpen,
            "Adds subtle HDR texture crispness before brightness boosting. Turning this off disables both stationary and camera-motion sharpening.");
        if (cfg.enable_neural_sharpen) {
            changed |= SliderFloatWithReset("Stationary Sharpening Amount", cfg.neural_sharpen_intensity,
                kDefaults.neural_sharpen_intensity, 0.0f, 2.0f, "%.2f",
                "Sharpening strength when the camera is still. Set to 0 with Extra Sharpening During Camera Pans above 0 to sharpen only while panning.");
            changed |= SliderFloatWithReset("Extra Sharpening During Camera Pans", cfg.neural_sharpen_motion_boost,
                kDefaults.neural_sharpen_motion_boost, 0.0f, 2.0f, "%.2f",
                "Adds extra crispness during fast camera movement at a steady real-time rate across all framerates. Set to 0 to disable motion tracking.");
        }
    }
    if (reset_sharpen) { ResetSharpenSection(cfg); changed = true; }

    bool reset_tools = false;
    if (BeginSectionWithReset("Compare & Stats Tools", false, IsToolsSectionModified(cfg), reset_tools)) {
        changed |= CheckboxWithReset("Split-Screen Before / After", cfg.enable_split_screen_compare, kDefaults.enable_split_screen_compare,
            "Shows the original unboosted image on the left and the boosted image on the right.");
        if (cfg.enable_split_screen_compare) {
            changed |= SliderFloatWithReset("Split-Screen Divider Position", cfg.split_screen_position,
                kDefaults.split_screen_position, 0.0f, 1.0f, "%.2f",
                "Moves the vertical Before / After line across the screen.");
        }
        changed |= CheckboxWithReset("Show On-Screen Brightness Stats", cfg.show_osd, kDefaults.show_osd,
            "Displays live input brightness, boosted brightness, peak nits, and HDR signal mode.");
        if (cfg.show_osd) {
            changed |= SliderFloatWithReset("Stats Text Brightness", cfg.osd_brightness,
                kDefaults.osd_brightness, 0.05f, 1.0f, "%.2f",
                "Adjusts how bright the on-screen stats text appears.");
        }
    }
    if (reset_tools) { ResetToolsSection(cfg); changed = true; }

    bool reset_adv = false;
    if (BeginSectionWithReset("Advanced", false, IsAdvancedSectionModified(cfg), reset_adv)) {
        {
            const float bps = g_gpu.ui_boosts_per_sec.load(std::memory_order_acquire);
            const float pps = g_gpu.ui_presents_per_sec.load(std::memory_order_acquire);
            const float gms = g_gpu.ui_gpu_pass_ms.load(std::memory_order_acquire);
            char gpu_buf[64] = {};
            if (gms >= 0.0f) {
                if (pps >= 1.0f && bps >= 0.5f) {
                    const double ms_per_pres = static_cast<double>(gms) * (static_cast<double>(bps) / static_cast<double>(pps));
                    const double gpu_pct = static_cast<double>(gms) * static_cast<double>(bps) * 0.1;
                    std::snprintf(gpu_buf, sizeof(gpu_buf), "%.2f ms/call (%.2f ms/pres, %.1f%%)",
                                  static_cast<double>(gms), ms_per_pres, gpu_pct);
                } else {
                    std::snprintf(gpu_buf, sizeof(gpu_buf), "%.2f ms/call", static_cast<double>(gms));
                }
            } else {
                std::snprintf(gpu_buf, sizeof(gpu_buf), "--");
            }
            ImGui::TextDisabled(Tr("Stage: %s | Boosts/s: %.1f | Presents/s: %.1f | GPU: %s"),
                                Tr(prefg ? "Pre-FG 1x" : "Post-FG"),
                                static_cast<double>(bps),
                                static_cast<double>(pps),
                                gpu_buf);
            if (ImGui::SmallButton(Tr("Log 2s Pre-FG Diagnostics"))) {
                g_diag_log_until_ms.store(GetSteadyNowMs() + 2000ull, std::memory_order_release);
                reshade::log::message(reshade::log::level::info,
                    "FO32U2P_EOTF_PreFG: Started 2-second Pre-FG diagnostic capture.");
            }
            HelpTooltip("Writes 2 seconds of Pre-FG barrier, copy, and ring-lock events to ReShade.log for troubleshooting Frame Generation.");
        }

        changed |= SliderFloatWithReset("Dark Shadow Lift Fade Range (Nits)", cfg.near_black_lift_range_nits,
            kDefaults.near_black_lift_range_nits, 0.5f, 50.0f, "%.1f",
            "Brightness range where Dark Shadow Lift smoothly fades back to normal.");
        changed |= SliderFloatWithReset("Highlight Color Protection Onset", cfg.color_preserving_boost_knee,
            kDefaults.color_preserving_boost_knee, 0.50f, 0.98f, "%.2f",
            "Controls how close to maximum brightness color protection starts holding back boost (0.85 recommended).");
        changed |= SliderFloatWithReset("Peak Roll-Off Softness", cfg.boost_roll_off_shape,
            kDefaults.boost_roll_off_shape, 0.25f, 4.0f, "%.2f",
            "Controls how early highlights taper toward your Peak Brightness Limit.");
        changed |= SliderFloatWithReset("Brightness Transition Time (Seconds)", cfg.transition_speed,
            kDefaults.transition_speed, 0.0f, 2.0f, "%.2f",
            "Smoothness time in real-world seconds so brightness adapts naturally at any framerate (0 = instant).");
        changed |= SliderFloatWithReset("Bright-to-Dark Speedup Scale", cfg.transition_fall_scale,
            kDefaults.transition_fall_scale, 0.1f, 2.0f, "%.2f",
            "Speeds up fade-out when entering a dark scene so bright boost does not linger.");
        changed |= SliderIntWithReset("Screen Scan Speed (Updates/Sec)", cfg.apl_measurement_rate,
            kDefaults.apl_measurement_rate, 30, 360,
            "Sets how many screen bands are measured per real-world second regardless of FPS (120 = full screen refresh every 50 ms).");
        changed |= SliderFloatWithReset("Hold Boost Above Scene Brightness (%)", cfg.compensation_freeze_apl_pct,
            kDefaults.compensation_freeze_apl_pct, 0.0f, 95.0f, "%.1f",
            "Freezes the monitor dimming boost curve above this overall screen brightness percentage (0 = off, uses full 3% to 100% curve).");
        changed |= SliderFloatWithReset("Panel Reference White for APL Meter (Nits)", cfg.apl_reference_white_nits,
            kDefaults.apl_reference_white_nits, 10.0f, fo32_runtime::kMonitorMaxNits, "%.0f",
            "Brightness level (in nits) treated as 100% APL by the panel dimming table and saturated-highlight ceiling (1000 default for Peak 1000 OLEDs).");
    }
    if (reset_adv) { ResetAdvancedSection(cfg); changed = true; }

    ImGui::Separator();
    if (ImGui::Button(Tr("Reset All to FO32U2P Defaults"))) {
        cfg = kDefaults;
        g_hk_eotf_tracker.Reset();
        changed = true;
    }
    HelpTooltip("Resets all add-on settings to FO32U2P defaults and clears your keyboard hotkey.");

    if (any_hotkey_active) {
        g_hotkey_active_until_ms.store(
            fo32_runtime::HotkeyEdgeTracker::SteadyNowMs() + 250,
            std::memory_order_release);
    }

    if (changed) {
        const bool coalesce_drag = ImGui::IsAnyItemActive();
        PendingSettingsSave save_job{};
        {
            std::lock_guard<std::mutex> lock(g_cfg_mutex);
            const AddonConfig prev_cfg = g_cfg;
            g_cfg = cfg;
            save_job = PrepareSaveSettingsLocked(runtime, prev_cfg);
        }
        DispatchPendingSettingsSave(std::move(save_job), coalesce_drag);
    }
}

} // namespace fo32_prefg_internal

using namespace fo32_prefg_internal;

// ============================================================================
// 10. DLL Entry Point
// ============================================================================

extern "C" __declspec(dllexport) const char *NAME = "FO32U2P HDR Brightness Boost (Pre-FG)";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Gigabyte AORUS FO32U2P (F06) HDR brightness recovery running 1x per native frame before DLSS/FSR Frame Generation.";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID) {
    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        if (!reshade::register_addon(hModule))
            return FALSE;
        reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
        reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::register_event<reshade::addon_event::init_effect_runtime>(OnInitEffectRuntime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyEffectRuntime);
        reshade::register_event<reshade::addon_event::destroy_command_queue>(OnDestroyCommandQueue);
        reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
        reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
        reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
        reshade::register_event<reshade::addon_event::init_resource_view>(OnInitResourceView);
        reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
        reshade::register_event<reshade::addon_event::init_command_list>(OnInitCommandList);
        reshade::register_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
        reshade::register_event<reshade::addon_event::reset_command_list>(OnResetCommandList);
        reshade::register_event<reshade::addon_event::destroy_command_list>(OnDestroyCommandList);
        reshade::register_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
        reshade::register_event<reshade::addon_event::bind_descriptor_tables>(OnBindDescriptorTables);
        reshade::register_event<reshade::addon_event::push_constants>(OnPushConstants);
        reshade::register_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
        reshade::register_event<reshade::addon_event::begin_render_pass>(OnBeginRenderPass);
        reshade::register_event<reshade::addon_event::end_render_pass>(OnEndRenderPass);
        reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
        reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
        reshade::register_event<reshade::addon_event::barrier>(OnBarrier);
        reshade::register_event<reshade::addon_event::execute_command_list>(OnExecuteCommandList);
        reshade::register_event<reshade::addon_event::present>(OnPresent);
        reshade::register_event<reshade::addon_event::reshade_begin_effects>(OnReShadeBeginEffects);
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(OnReShadeFinishEffects);
        reshade::register_event<reshade::addon_event::reshade_present>(OnReShadePresent);
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnReShadeOpenOverlay);
        reshade::register_overlay(kOverlayTitle, DrawSettingsOverlay);
        break;

    case DLL_PROCESS_DETACH:
        fo32_runtime::OnDllDetachAsyncIniSaver();
        SetOverlayTextTrackerRegistered(false);
        g_shot_ctrl.CancelAndUnregister(OnSuppressScreenshotOverlay);
        reshade::unregister_overlay(kOverlayTitle, DrawSettingsOverlay);
        reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(OnReShadeOpenOverlay);
        reshade::unregister_event<reshade::addon_event::reshade_present>(OnReShadePresent);
        reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(OnReShadeFinishEffects);
        reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(OnReShadeBeginEffects);
        reshade::unregister_event<reshade::addon_event::present>(OnPresent);
        reshade::unregister_event<reshade::addon_event::execute_command_list>(OnExecuteCommandList);
        reshade::unregister_event<reshade::addon_event::barrier>(OnBarrier);
        reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
        reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
        reshade::unregister_event<reshade::addon_event::end_render_pass>(OnEndRenderPass);
        reshade::unregister_event<reshade::addon_event::begin_render_pass>(OnBeginRenderPass);
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
        reshade::unregister_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
        reshade::unregister_event<reshade::addon_event::push_constants>(OnPushConstants);
        reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(OnBindDescriptorTables);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
        reshade::unregister_event<reshade::addon_event::destroy_command_list>(OnDestroyCommandList);
        reshade::unregister_event<reshade::addon_event::reset_command_list>(OnResetCommandList);
        reshade::unregister_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
        reshade::unregister_event<reshade::addon_event::init_command_list>(OnInitCommandList);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
        reshade::unregister_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
        reshade::unregister_event<reshade::addon_event::init_resource_view>(OnInitResourceView);
        reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
        reshade::unregister_event<reshade::addon_event::init_resource>(OnInitResource);
        reshade::unregister_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
        reshade::unregister_event<reshade::addon_event::destroy_command_queue>(OnDestroyCommandQueue);
        reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyEffectRuntime);
        reshade::unregister_event<reshade::addon_event::init_effect_runtime>(OnInitEffectRuntime);
        reshade::unregister_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::unregister_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::unregister_event<reshade::addon_event::init_device>(OnInitDevice);
        reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}
