#pragma once
// ============================================================================
// fo32u2p_eotf_runtime.hpp — Canonical Shared C++20 FO32U2P EOTF Runtime Core
// ============================================================================
// Single source of truth shared 1:1 between:
//   - FO32U2P_EOTF_PreFG.addon64 (Gigabyte AORUS FO32U2P Firmware Analysis)
//   - WuWa_GlareBloom_EOTF.addon64 (WuWa_GlareBloom / WuWa_HDR_FO32U2P_Suite)
//
// Contains:
//   1. EotfConfig + kEotfDefaults + 224-byte EotfAddonCB + BuildEotfAddonCB()
//   2. Atomic preset-first INI persistence (UTF-8 BOM / CRLF / LF preserving)
//   3. ReShade KeyScreenshot hotkey reader
//   4. HDR format/color-space detection + D3D12 Typed UAV Load feature check
//   5. Section modification & reset helpers
// ============================================================================

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fo32_runtime {

// ============================================================================
// 0. Monitor Profile Constants (Keep synced with fo32u2p_f06_eotf_core.hlsli)
// ============================================================================
// Tuned for Gigabyte AORUS FO32U2P (Peak 1000, Firmware F06).
// Edit this block alongside the top block of fo32u2p_f06_eotf_core.hlsli to
// adapt default values and slider ranges for another OLED display.
inline constexpr float kMonitorDefaultRollOffNits  = 1000.0f;
inline constexpr float kMonitorDefaultRefWhiteNits = 1000.0f;
inline constexpr float kMonitorMaxNits             = 4000.0f;
inline constexpr float kMonitorDefaultPerApl03     = 0.40f;
inline constexpr float kMonitorDefaultPerApl05     = 0.80f;
inline constexpr float kMonitorDefaultPerApl07     = 0.90f;
inline constexpr float kMonitorDefaultPerApl10     = 0.80f;
inline constexpr float kMonitorDefaultPerApl14     = 0.65f;
inline constexpr float kMonitorDefaultPerApl18     = 0.54f;
inline constexpr float kMonitorDefaultPerApl22     = 0.50f;
inline constexpr float kMonitorDefaultPerApl25     = 0.50f;
inline constexpr float kMonitorDefaultPerApl35     = 0.50f;
inline constexpr float kMonitorDefaultPerApl50     = 0.50f;
inline constexpr float kMonitorDefaultPerApl75     = 0.50f;
inline constexpr float kMonitorDefaultPerApl100    = 0.50f;

// ============================================================================
// 1. Shared Constant Buffer (224 bytes / 56 DWORDs) & EOTF Settings
// ============================================================================

inline constexpr uint32_t kCbFlagInstantSettingsSnap = 1u;

struct alignas(16) EotfAddonCB {
    uint32_t BufferWidth;
    uint32_t BufferHeight;
    float    BufferRcpWidth;
    float    BufferRcpHeight;

    uint32_t MeasurementClockTenthMs;
    uint32_t EnableEOTFBoost;
    uint32_t BoostMode;                 // 0 = Fast, 1 = Full
    int32_t  EffectiveInputMode;        // 0 = scRGB, 1 = PQ, 4 = RenoDX Pre-UI FP16

    float    MaxAPLBoostStrength;
    float    BoostRollOff;
    float    HighlightContrastStrength;
    uint32_t EnableShadowProtection;

    float    ShadowProtectNits;
    uint32_t EnableNearBlackLift;
    float    NearBlackLiftNits;
    float    NearBlackLiftRangeNits;

    uint32_t EnableColorPreserve;
    float    ColorPreservingBoostPercent;
    float    ColorPreservingBoostKnee;
    float    BoostRollOffShape;

    uint32_t EnablePerAPLBoostStrength;
    uint32_t APLMeasurementRate;
    float    TransitionSpeed;
    float    TransitionFallScale;

    float    PerAPLStrength03_10[4];
    float    PerAPLStrength14_25[4];
    float    PerAPLStrength35_100[4];

    float    CompensationFreezeAPLPercent;
    float    APLReferenceWhiteNits;
    uint32_t EnableNeuralSharpen;
    float    NeuralSharpenIntensity;

    float    NeuralSharpenMotionBoost;
    uint32_t EnableSplitScreenCompare;
    float    SplitScreenPosition;
    uint32_t ShowOSD;

    float    OSDBrightness;
    uint32_t RollingPhases;
    uint32_t TileCountX;
    uint32_t TileCountY;

    uint32_t RollingRowSlots;
    uint32_t HalfWidth;
    uint32_t HalfHeight;
    float    PreUIWhiteNits;

    int32_t  PreUIGamma;                // 0 = sRGB, 1 = Gamma 2.2, 2 = Gamma 2.4
    uint32_t HudMeasurePass;            // 0 = Pre-UI post-boost, 1 = Post-UI final, 2 = Clear HUD APL state
    uint32_t UseHudAplDelta;            // 1 = include measured Post-UI HUD APL delta in solver (Before-HUD 3D-only mode)
    uint32_t SettingsFlags;             // Bit 0: kCbFlagInstantSettingsSnap (1-frame instant settings snap)
};

static_assert(sizeof(EotfAddonCB) == 224, "EotfAddonCB must stay 224 bytes (56 DWORDs)");
static_assert((sizeof(EotfAddonCB) % 16) == 0, "EotfAddonCB must be 16-byte aligned");
static_assert((sizeof(EotfAddonCB) / sizeof(uint32_t)) + 3 <= 64, "DX12 root signature 64-DWORD budget");

struct EotfConfig {
    bool  enable_eotf_boost             = true;
    int   boost_mode                    = 1;     // 0 = Fast, 1 = Full
    bool  exclude_from_screenshots      = true;
    float max_apl_boost_strength        = 1.00f;
    float boost_roll_off                = kMonitorDefaultRollOffNits;
    float highlight_contrast_strength   = 75.0f;
    bool  enable_shadow_protection      = true;
    float shadow_protect_nits           = 1.50f;
    bool  enable_near_black_lift        = false;
    float near_black_lift_nits          = 0.20f;
    bool  enable_color_preserve         = true;
    float color_preserving_boost_pct    = 100.0f;

    // Collapsed: Per-Brightness-Level Fine Tuning
    bool  enable_per_apl_boost_strength = true;
    float per_apl_03                    = kMonitorDefaultPerApl03;
    float per_apl_05                    = kMonitorDefaultPerApl05;
    float per_apl_07                    = kMonitorDefaultPerApl07;
    float per_apl_10                    = kMonitorDefaultPerApl10;
    float per_apl_14                    = kMonitorDefaultPerApl14;
    float per_apl_18                    = kMonitorDefaultPerApl18;
    float per_apl_22                    = kMonitorDefaultPerApl22;
    float per_apl_25                    = kMonitorDefaultPerApl25;
    float per_apl_35                    = kMonitorDefaultPerApl35;
    float per_apl_50                    = kMonitorDefaultPerApl50;
    float per_apl_75                    = kMonitorDefaultPerApl75;
    float per_apl_100                   = kMonitorDefaultPerApl100;

    // Collapsed: Optional HDR Sharpening
    bool  enable_neural_sharpen         = false;
    float neural_sharpen_intensity      = 0.25f;
    float neural_sharpen_motion_boost   = 0.00f;

    // Collapsed: Compare & Stats Tools
    bool  enable_split_screen_compare   = false;
    float split_screen_position         = 0.50f;
    bool  show_osd                      = false;
    float osd_brightness                = 0.50f;

    // Collapsed: Advanced
    int   hook_timing                   = 0;     // 0 = Automatic (Before Frame Gen), 1 = Force Standard, 2 = Before HUD (3D Only, WuWa)
    int   hdr_input_mode                = 0;     // 0 = Auto, 1 = HDR10 (PQ), 2 = Windows Linear HDR (scRGB)
    float near_black_lift_range_nits    = 10.0f;
    float color_preserving_boost_knee   = 0.85f;
    float boost_roll_off_shape          = 1.25f;
    float transition_speed              = 0.15f;
    float transition_fall_scale         = 0.65f;
    int   apl_measurement_rate          = 120;
    float compensation_freeze_apl_pct   = 0.0f;
    float apl_reference_white_nits      = kMonitorDefaultRefWhiteNits;
    int   hotkey_eotf                   = 0;     // VK code (0 = unbound; cleared by Reset All)
};

inline constexpr EotfConfig kEotfBaseDefaults{};

inline bool ComputeEotfNeed(const EotfConfig &c) {
    return c.enable_eotf_boost || c.enable_neural_sharpen ||
           c.enable_split_screen_compare || c.show_osd;
}

// True when all EOTF APL/boost/display rendering fields match (ignoring hotkeys & non-APL UI/screenshot toggles).
// Used so hotkey edits or companion Glare-only edits never trigger unnecessary 6-phase APL instant-snap cycles.
inline bool EotfRenderSettingsEqual(const EotfConfig &a, const EotfConfig &b) {
    auto feq = [](float x, float y) noexcept { return std::fabs(x - y) <= 1e-6f; };
    return a.enable_eotf_boost == b.enable_eotf_boost &&
           a.boost_mode == b.boost_mode &&
           feq(a.max_apl_boost_strength, b.max_apl_boost_strength) &&
           feq(a.boost_roll_off, b.boost_roll_off) &&
           feq(a.highlight_contrast_strength, b.highlight_contrast_strength) &&
           a.enable_shadow_protection == b.enable_shadow_protection &&
           feq(a.shadow_protect_nits, b.shadow_protect_nits) &&
           a.enable_near_black_lift == b.enable_near_black_lift &&
           feq(a.near_black_lift_nits, b.near_black_lift_nits) &&
           a.enable_color_preserve == b.enable_color_preserve &&
           feq(a.color_preserving_boost_pct, b.color_preserving_boost_pct) &&
           a.enable_per_apl_boost_strength == b.enable_per_apl_boost_strength &&
           feq(a.per_apl_03, b.per_apl_03) &&
           feq(a.per_apl_05, b.per_apl_05) &&
           feq(a.per_apl_07, b.per_apl_07) &&
           feq(a.per_apl_10, b.per_apl_10) &&
           feq(a.per_apl_14, b.per_apl_14) &&
           feq(a.per_apl_18, b.per_apl_18) &&
           feq(a.per_apl_22, b.per_apl_22) &&
           feq(a.per_apl_25, b.per_apl_25) &&
           feq(a.per_apl_35, b.per_apl_35) &&
           feq(a.per_apl_50, b.per_apl_50) &&
           feq(a.per_apl_75, b.per_apl_75) &&
           feq(a.per_apl_100, b.per_apl_100) &&
           a.show_osd == b.show_osd &&
           a.hook_timing == b.hook_timing &&
           a.hdr_input_mode == b.hdr_input_mode &&
           feq(a.near_black_lift_range_nits, b.near_black_lift_range_nits) &&
           feq(a.color_preserving_boost_knee, b.color_preserving_boost_knee) &&
           feq(a.boost_roll_off_shape, b.boost_roll_off_shape) &&
           feq(a.transition_speed, b.transition_speed) &&
           feq(a.transition_fall_scale, b.transition_fall_scale) &&
           a.apl_measurement_rate == b.apl_measurement_rate &&
           feq(a.compensation_freeze_apl_pct, b.compensation_freeze_apl_pct) &&
           feq(a.apl_reference_white_nits, b.apl_reference_white_nits);
}

inline uint32_t GetMeasurementClockTenthMs(std::chrono::steady_clock::time_point start) noexcept {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();
    const uint64_t ticks = (us > 0) ? static_cast<uint64_t>(us / 100ll) : 0ull;
    return static_cast<uint32_t>(ticks);
}

inline uint32_t GetMeasurementClockTenthMs() noexcept {
    static const auto s_start = std::chrono::steady_clock::now();
    return GetMeasurementClockTenthMs(s_start);
}

inline EotfAddonCB BuildEotfAddonCB(uint32_t w, uint32_t h, const EotfConfig &cfg,
                                    float eff_rolloff, int eff_mode, uint32_t clock_tenth_ms,
                                    float pre_ui_white_nits = 203.0f, int pre_ui_gamma = 1,
                                    uint32_t hud_measure_pass = 0u, uint32_t use_hud_apl_delta = 0u,
                                    uint32_t settings_flags = 0u) {
    EotfAddonCB cb = {};
    cb.BufferWidth = w;
    cb.BufferHeight = h;
    cb.BufferRcpWidth = 1.0f / static_cast<float>((std::max)(w, 1u));
    cb.BufferRcpHeight = 1.0f / static_cast<float>((std::max)(h, 1u));

    cb.MeasurementClockTenthMs = clock_tenth_ms;
    cb.EnableEOTFBoost = cfg.enable_eotf_boost ? 1u : 0u;
    cb.BoostMode = static_cast<uint32_t>(std::clamp(cfg.boost_mode, 0, 1));
    cb.EffectiveInputMode = eff_mode;

    cb.MaxAPLBoostStrength = cfg.max_apl_boost_strength;
    cb.BoostRollOff = eff_rolloff;
    cb.HighlightContrastStrength = cfg.highlight_contrast_strength;
    cb.EnableShadowProtection = cfg.enable_shadow_protection ? 1u : 0u;

    cb.ShadowProtectNits = cfg.shadow_protect_nits;
    cb.EnableNearBlackLift = cfg.enable_near_black_lift ? 1u : 0u;
    cb.NearBlackLiftNits = cfg.near_black_lift_nits;
    cb.NearBlackLiftRangeNits = cfg.near_black_lift_range_nits;

    cb.EnableColorPreserve = cfg.enable_color_preserve ? 1u : 0u;
    cb.ColorPreservingBoostPercent = cfg.color_preserving_boost_pct;
    cb.ColorPreservingBoostKnee = cfg.color_preserving_boost_knee;
    cb.BoostRollOffShape = cfg.boost_roll_off_shape;

    cb.EnablePerAPLBoostStrength = cfg.enable_per_apl_boost_strength ? 1u : 0u;
    cb.APLMeasurementRate = static_cast<uint32_t>(std::clamp(cfg.apl_measurement_rate, 30, 360));
    cb.TransitionSpeed = cfg.transition_speed;
    cb.TransitionFallScale = cfg.transition_fall_scale;

    cb.PerAPLStrength03_10[0] = cfg.per_apl_03;
    cb.PerAPLStrength03_10[1] = cfg.per_apl_05;
    cb.PerAPLStrength03_10[2] = cfg.per_apl_07;
    cb.PerAPLStrength03_10[3] = cfg.per_apl_10;

    cb.PerAPLStrength14_25[0] = cfg.per_apl_14;
    cb.PerAPLStrength14_25[1] = cfg.per_apl_18;
    cb.PerAPLStrength14_25[2] = cfg.per_apl_22;
    cb.PerAPLStrength14_25[3] = cfg.per_apl_25;

    cb.PerAPLStrength35_100[0] = cfg.per_apl_35;
    cb.PerAPLStrength35_100[1] = cfg.per_apl_50;
    cb.PerAPLStrength35_100[2] = cfg.per_apl_75;
    cb.PerAPLStrength35_100[3] = cfg.per_apl_100;

    cb.CompensationFreezeAPLPercent = cfg.compensation_freeze_apl_pct;
    cb.APLReferenceWhiteNits = cfg.apl_reference_white_nits;
    cb.EnableNeuralSharpen = cfg.enable_neural_sharpen ? 1u : 0u;
    cb.NeuralSharpenIntensity = cfg.neural_sharpen_intensity;

    cb.NeuralSharpenMotionBoost = cfg.neural_sharpen_motion_boost;
    cb.EnableSplitScreenCompare = cfg.enable_split_screen_compare ? 1u : 0u;
    cb.SplitScreenPosition = cfg.split_screen_position;
    cb.ShowOSD = cfg.show_osd ? 1u : 0u;

    cb.OSDBrightness = cfg.osd_brightness;
    cb.RollingPhases = 6u;
    cb.TileCountX = (w + 31u) / 32u;
    cb.TileCountY = (h + 31u) / 32u;

    cb.RollingRowSlots = (cb.TileCountY + cb.RollingPhases - 1u) / cb.RollingPhases;
    cb.HalfWidth = (w + 1u) / 2u;
    cb.HalfHeight = (h + 1u) / 2u;
    cb.PreUIWhiteNits = pre_ui_white_nits;
    cb.PreUIGamma = std::clamp(pre_ui_gamma, 0, 2);
    cb.HudMeasurePass = hud_measure_pass;
    cb.UseHudAplDelta = use_hud_apl_delta;
    cb.SettingsFlags = settings_flags;
    return cb;
}

// ============================================================================
// 2. Preset-First Atomic INI Persistence Helpers
// ============================================================================

inline std::string TrimCopy(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

inline bool ParseIniBool(const std::string &v, bool fallback) {
    std::string t = TrimCopy(v);
    for (char &c : t) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (t == "1" || t == "true" || t == "yes" || t == "on") return true;
    if (t == "0" || t == "false" || t == "no" || t == "off") return false;
    return fallback;
}

inline int ParseIniInt(const std::string &v, int fallback) {
    std::string t = TrimCopy(v);
    if (t.empty()) return fallback;
    char *endp = nullptr;
    long val = std::strtol(t.c_str(), &endp, 10);
    if (endp == t.c_str()) return fallback;
    return static_cast<int>(val);
}

inline float ParseIniFloat(const std::string &v, float fallback) {
    std::string t = TrimCopy(v);
    if (t.empty()) return fallback;
    char *endp = nullptr;
    float val = std::strtof(t.c_str(), &endp);
    if (endp == t.c_str() || !std::isfinite(val)) return fallback;
    return val;
}

inline std::filesystem::path Utf8ToPath(const std::string &utf8) {
    if (utf8.empty()) return {};
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) return std::filesystem::path(utf8);
    std::wstring w(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), wlen);
    return std::filesystem::path(w);
}

inline std::unordered_map<std::string, std::string> ReadIniSectionFromFile(
    const std::string &path_utf8, const char *section_name) {
    std::unordered_map<std::string, std::string> out;
    if (path_utf8.empty()) return out;

    std::error_code ec;
    const std::filesystem::path p = Utf8ToPath(path_utf8);
    if (!std::filesystem::exists(p, ec)) return out;

    std::ifstream in(p, std::ios::in | std::ios::binary);
    if (!in) return out;

    std::string line;
    bool in_sec = false;
    bool first_line = true;
    while (std::getline(in, line)) {
        if (first_line) {
            first_line = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        std::string t = TrimCopy(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.front() == '[' && t.back() == ']') {
            std::string sec = TrimCopy(t.substr(1, t.size() - 2));
            in_sec = (_stricmp(sec.c_str(), section_name) == 0);
            continue;
        }
        if (!in_sec) continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = TrimCopy(t.substr(0, eq));
        std::string v = TrimCopy(t.substr(eq + 1));
        if (!k.empty()) out[k] = v;
    }
    return out;
}

inline std::string FormatBoolIni(bool v) { return v ? "1" : "0"; }
inline std::string FormatIntIni(int v) { return std::to_string(v); }
inline std::string FormatFloatIni(float v) {
    char buf[48] = {};
    std::snprintf(buf, sizeof(buf), "%.6f", static_cast<double>(v));
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.push_back('0');
    }
    return s;
}

inline std::vector<std::pair<std::string, std::string>> SerializeEotfConfigPairs(const EotfConfig &c) {
    return {
        { "EnableEOTFBoost",              FormatBoolIni(c.enable_eotf_boost) },
        { "BoostMode",                    FormatIntIni(c.boost_mode) },
        { "ExcludeFromScreenshots",       FormatBoolIni(c.exclude_from_screenshots) },
        { "MaxAPLBoostStrength",          FormatFloatIni(c.max_apl_boost_strength) },
        { "BoostRollOff",                 FormatFloatIni(c.boost_roll_off) },
        { "HighlightContrastStrength",    FormatFloatIni(c.highlight_contrast_strength) },
        { "EnableShadowProtection",       FormatBoolIni(c.enable_shadow_protection) },
        { "ShadowProtectNits",            FormatFloatIni(c.shadow_protect_nits) },
        { "EnableNearBlackLift",          FormatBoolIni(c.enable_near_black_lift) },
        { "NearBlackLiftNits",            FormatFloatIni(c.near_black_lift_nits) },
        { "EnableColorPreserve",          FormatBoolIni(c.enable_color_preserve) },
        { "ColorPreservingBoostPercent",  FormatFloatIni(c.color_preserving_boost_pct) },

        { "EnablePerAPLBoostStrength",    FormatBoolIni(c.enable_per_apl_boost_strength) },
        { "APLBoostStrength03",           FormatFloatIni(c.per_apl_03) },
        { "APLBoostStrength05",           FormatFloatIni(c.per_apl_05) },
        { "APLBoostStrength07",           FormatFloatIni(c.per_apl_07) },
        { "APLBoostStrength10",           FormatFloatIni(c.per_apl_10) },
        { "APLBoostStrength14",           FormatFloatIni(c.per_apl_14) },
        { "APLBoostStrength18",           FormatFloatIni(c.per_apl_18) },
        { "APLBoostStrength22",           FormatFloatIni(c.per_apl_22) },
        { "APLBoostStrength25",           FormatFloatIni(c.per_apl_25) },
        { "APLBoostStrength35",           FormatFloatIni(c.per_apl_35) },
        { "APLBoostStrength50",           FormatFloatIni(c.per_apl_50) },
        { "APLBoostStrength75",           FormatFloatIni(c.per_apl_75) },
        { "APLBoostStrength100",          FormatFloatIni(c.per_apl_100) },

        { "EnableNeuralSharpen",          FormatBoolIni(c.enable_neural_sharpen) },
        { "NeuralSharpenIntensity",       FormatFloatIni(c.neural_sharpen_intensity) },
        { "NeuralSharpenMotionBoost",     FormatFloatIni(c.neural_sharpen_motion_boost) },

        { "EnableSplitScreenCompare",     FormatBoolIni(c.enable_split_screen_compare) },
        { "SplitScreenPosition",          FormatFloatIni(c.split_screen_position) },
        { "ShowOSD",                      FormatBoolIni(c.show_osd) },
        { "OSDBrightness",                FormatFloatIni(c.osd_brightness) },

        { "HookTiming",                   FormatIntIni(c.hook_timing) },
        { "HdrSignalMode",                FormatIntIni(c.hdr_input_mode) },
        { "NearBlackLiftRangeNits",       FormatFloatIni(c.near_black_lift_range_nits) },
        { "COLOR_PRESERVING_BOOST_KNEE",  FormatFloatIni(c.color_preserving_boost_knee) },
        { "BoostRollOffShape",            FormatFloatIni(c.boost_roll_off_shape) },
        { "TransitionSpeed",              FormatFloatIni(c.transition_speed) },
        { "TransitionFallScale",          FormatFloatIni(c.transition_fall_scale) },
        { "APLMeasurementRate",           FormatIntIni(c.apl_measurement_rate) },
        { "CompensationFreezeAPLPercent", FormatFloatIni(c.compensation_freeze_apl_pct) },
        { "APLReferenceWhiteNits",        FormatFloatIni(c.apl_reference_white_nits) },
        { "HotkeyEOTF",                   FormatIntIni(c.hotkey_eotf) },
    };
}

inline bool ApplyEotfKeyValue(const std::string &key, const std::string &val, EotfConfig &c) {
    if      (key == "EnableEOTFBoost")              c.enable_eotf_boost = ParseIniBool(val, c.enable_eotf_boost);
    else if (key == "BoostMode")                    c.boost_mode = std::clamp(ParseIniInt(val, c.boost_mode), 0, 1);
    else if (key == "ExcludeFromScreenshots")       c.exclude_from_screenshots = ParseIniBool(val, c.exclude_from_screenshots);
    else if (key == "MaxAPLBoostStrength")          c.max_apl_boost_strength = std::clamp(ParseIniFloat(val, c.max_apl_boost_strength), 0.0f, 2.0f);
    else if (key == "BoostRollOff")                 c.boost_roll_off = std::clamp(ParseIniFloat(val, c.boost_roll_off), 0.0f, kMonitorMaxNits);
    else if (key == "HighlightContrastStrength")    c.highlight_contrast_strength = std::clamp(ParseIniFloat(val, c.highlight_contrast_strength), 0.0f, 150.0f);
    else if (key == "EnableShadowProtection")       c.enable_shadow_protection = ParseIniBool(val, c.enable_shadow_protection);
    else if (key == "ShadowProtectNits")            c.shadow_protect_nits = std::clamp(ParseIniFloat(val, c.shadow_protect_nits), 0.0f, 15.0f);
    else if (key == "EnableNearBlackLift")          c.enable_near_black_lift = ParseIniBool(val, c.enable_near_black_lift);
    else if (key == "NearBlackLiftNits")            c.near_black_lift_nits = std::clamp(ParseIniFloat(val, c.near_black_lift_nits), 0.0f, 5.0f);
    else if (key == "EnableColorPreserve")          c.enable_color_preserve = ParseIniBool(val, c.enable_color_preserve);
    else if (key == "ColorPreservingBoostPercent")  c.color_preserving_boost_pct = std::clamp(ParseIniFloat(val, c.color_preserving_boost_pct), 0.0f, 100.0f);

    else if (key == "EnablePerAPLBoostStrength")    c.enable_per_apl_boost_strength = ParseIniBool(val, c.enable_per_apl_boost_strength);
    else if (key == "APLBoostStrength03")           c.per_apl_03  = std::clamp(ParseIniFloat(val, c.per_apl_03), 0.0f, 2.0f);
    else if (key == "APLBoostStrength05")           c.per_apl_05  = std::clamp(ParseIniFloat(val, c.per_apl_05), 0.0f, 2.0f);
    else if (key == "APLBoostStrength07")           c.per_apl_07  = std::clamp(ParseIniFloat(val, c.per_apl_07), 0.0f, 2.0f);
    else if (key == "APLBoostStrength10")           c.per_apl_10  = std::clamp(ParseIniFloat(val, c.per_apl_10), 0.0f, 2.0f);
    else if (key == "APLBoostStrength14")           c.per_apl_14  = std::clamp(ParseIniFloat(val, c.per_apl_14), 0.0f, 2.0f);
    else if (key == "APLBoostStrength18")           c.per_apl_18  = std::clamp(ParseIniFloat(val, c.per_apl_18), 0.0f, 2.0f);
    else if (key == "APLBoostStrength22")           c.per_apl_22  = std::clamp(ParseIniFloat(val, c.per_apl_22), 0.0f, 2.0f);
    else if (key == "APLBoostStrength25")           c.per_apl_25  = std::clamp(ParseIniFloat(val, c.per_apl_25), 0.0f, 2.0f);
    else if (key == "APLBoostStrength35")           c.per_apl_35  = std::clamp(ParseIniFloat(val, c.per_apl_35), 0.0f, 2.0f);
    else if (key == "APLBoostStrength50")           c.per_apl_50  = std::clamp(ParseIniFloat(val, c.per_apl_50), 0.0f, 2.0f);
    else if (key == "APLBoostStrength75")           c.per_apl_75  = std::clamp(ParseIniFloat(val, c.per_apl_75), 0.0f, 2.0f);
    else if (key == "APLBoostStrength100")          c.per_apl_100 = std::clamp(ParseIniFloat(val, c.per_apl_100), 0.0f, 2.0f);

    else if (key == "EnableNeuralSharpen")          c.enable_neural_sharpen = ParseIniBool(val, c.enable_neural_sharpen);
    else if (key == "NeuralSharpenIntensity")       c.neural_sharpen_intensity = std::clamp(ParseIniFloat(val, c.neural_sharpen_intensity), 0.0f, 2.0f);
    else if (key == "NeuralSharpenMotionBoost")     c.neural_sharpen_motion_boost = std::clamp(ParseIniFloat(val, c.neural_sharpen_motion_boost), 0.0f, 2.0f);

    else if (key == "EnableSplitScreenCompare")     c.enable_split_screen_compare = ParseIniBool(val, c.enable_split_screen_compare);
    else if (key == "SplitScreenPosition")          c.split_screen_position = std::clamp(ParseIniFloat(val, c.split_screen_position), 0.0f, 1.0f);
    else if (key == "ShowOSD")                      c.show_osd = ParseIniBool(val, c.show_osd);
    else if (key == "OSDBrightness")                c.osd_brightness = std::clamp(ParseIniFloat(val, c.osd_brightness), 0.05f, 1.0f);

    else if (key == "HookTiming")                   c.hook_timing = std::clamp(ParseIniInt(val, c.hook_timing), 0, 2);
    else if (key == "HdrSignalMode")                c.hdr_input_mode = std::clamp(ParseIniInt(val, c.hdr_input_mode), 0, 2);
    else if (key == "NearBlackLiftRangeNits")       c.near_black_lift_range_nits = std::clamp(ParseIniFloat(val, c.near_black_lift_range_nits), 0.5f, 50.0f);
    else if (key == "COLOR_PRESERVING_BOOST_KNEE")  c.color_preserving_boost_knee = std::clamp(ParseIniFloat(val, c.color_preserving_boost_knee), 0.50f, 0.98f);
    else if (key == "BoostRollOffShape")            c.boost_roll_off_shape = std::clamp(ParseIniFloat(val, c.boost_roll_off_shape), 0.25f, 4.0f);
    else if (key == "TransitionSpeed")              c.transition_speed = std::clamp(ParseIniFloat(val, c.transition_speed), 0.0f, 2.0f);
    else if (key == "TransitionFallScale")          c.transition_fall_scale = std::clamp(ParseIniFloat(val, c.transition_fall_scale), 0.1f, 2.0f);
    else if (key == "APLMeasurementRate")           c.apl_measurement_rate = std::clamp(ParseIniInt(val, c.apl_measurement_rate), 30, 360);
    else if (key == "CompensationFreezeAPLPercent") c.compensation_freeze_apl_pct = std::clamp(ParseIniFloat(val, c.compensation_freeze_apl_pct), 0.0f, 95.0f);
    else if (key == "APLReferenceWhiteNits")        c.apl_reference_white_nits = std::clamp(ParseIniFloat(val, c.apl_reference_white_nits), 10.0f, kMonitorMaxNits);
    else if (key == "HotkeyEOTF")                   c.hotkey_eotf = std::clamp(ParseIniInt(val, c.hotkey_eotf), 0, 255);
    else return false;
    return true;
}

inline void EnsureCollisionSafePresetBackup(const std::filesystem::path &target) {
    static std::mutex s_bak_mutex;
    static std::unordered_set<std::wstring> s_backed_up_this_session;

    std::lock_guard<std::mutex> lock(s_bak_mutex);
    const std::wstring key = target.wstring();
    if (s_backed_up_this_session.find(key) != s_backed_up_this_session.end())
        return;

    const std::filesystem::path primary_bak(key + L".bak");
    if (CopyFileW(target.c_str(), primary_bak.c_str(), TRUE)) {
        s_backed_up_this_session.insert(key);
        return;
    }
    if (GetLastError() == ERROR_FILE_EXISTS) {
        // A clean .bak already exists for this preset; do not leak a new PID-suffixed .bak every session.
        s_backed_up_this_session.insert(key);
    }
}

struct IniSectionBlock {
    const char *name = nullptr;
    std::vector<std::pair<std::string, std::string>> pairs;
};

namespace detail {
struct SavedSectionCopy {
    std::string name;
    std::vector<std::pair<std::string, std::string>> pairs;
};

inline std::wstring NormalizePresetPathKey(const std::filesystem::path &target) {
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(target, ec);
    if (ec || norm.empty())
        norm = target.lexically_normal();
    std::wstring key = norm.wstring();
    for (wchar_t &ch : key) {
        if (ch == L'/') ch = L'\\';
    }
    if (!key.empty())
        CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    return key;
}

struct PresetReconcileEntry {
    std::wstring key;
    std::string target_path_utf8;
    std::filesystem::path target_path;
    std::filesystem::file_time_type written_mtime{};
    uintmax_t written_size = 0;
    std::chrono::steady_clock::time_point written_tp{};
    std::vector<SavedSectionCopy> sections;
};

struct PresetReconcileState {
    static constexpr size_t kMaxEntries = 4;
    std::mutex mutex;
    std::atomic<bool> active{ false };
    std::chrono::steady_clock::time_point last_poll_tp{};
    std::vector<PresetReconcileEntry> entries;
};

inline PresetReconcileState &GetPresetReconcileState() {
    static PresetReconcileState s;
    return s;
}

inline void RecordPresetWrite(const std::string &path_utf8, const std::filesystem::path &target,
                              const std::vector<IniSectionBlock> &sections) {
    std::error_code ec_t, ec_s;
    const auto mtime = std::filesystem::last_write_time(target, ec_t);
    const auto fsize = std::filesystem::file_size(target, ec_s);
    if (ec_t || ec_s)
        return;

    const auto now = std::chrono::steady_clock::now();
    const std::wstring key = NormalizePresetPathKey(target);
    PresetReconcileState &st = GetPresetReconcileState();
    std::lock_guard<std::mutex> lock(st.mutex);
    const bool was_empty = st.entries.empty();

    PresetReconcileEntry *entry = nullptr;
    for (auto &existing : st.entries) {
        if (existing.key == key) {
            entry = &existing;
            break;
        }
    }
    if (!entry) {
        st.entries.erase(
            std::remove_if(st.entries.begin(), st.entries.end(),
                [&](const PresetReconcileEntry &e) {
                    return (now - e.written_tp) >= std::chrono::milliseconds(3500);
                }),
            st.entries.end());
        if (st.entries.size() >= PresetReconcileState::kMaxEntries) {
            auto oldest = std::min_element(st.entries.begin(), st.entries.end(),
                [](const PresetReconcileEntry &a, const PresetReconcileEntry &b) {
                    return a.written_tp < b.written_tp;
                });
            if (oldest != st.entries.end())
                st.entries.erase(oldest);
        }
        st.entries.push_back(PresetReconcileEntry{});
        entry = &st.entries.back();
        entry->key = key;
    }

    entry->target_path_utf8 = path_utf8;
    entry->target_path      = target;
    for (const auto &blk : sections) {
        if (!blk.name) continue;
        bool updated = false;
        for (auto &existing : entry->sections) {
            if (_stricmp(existing.name.c_str(), blk.name) == 0) {
                existing.pairs = blk.pairs;
                updated = true;
                break;
            }
        }
        if (!updated)
            entry->sections.push_back(SavedSectionCopy{ blk.name, blk.pairs });
    }
    entry->written_mtime = mtime;
    entry->written_size  = fsize;
    entry->written_tp    = now;
    if (was_empty)
        st.last_poll_tp = now;
    st.active.store(!st.entries.empty(), std::memory_order_release);
}
} // namespace detail

inline bool AtomicUpdateIniSectionsImpl(const std::string &path_utf8, const std::vector<IniSectionBlock> &sections, bool record_reconcile) {
    if (path_utf8.empty() || sections.empty()) return false;
    const std::filesystem::path target = Utf8ToPath(path_utf8);
    std::vector<std::string> lines;
    std::string newline_seq = "\r\n";
    bool had_bom = false;

    std::error_code ec;
    const bool target_existed = std::filesystem::exists(target, ec);
    if (target_existed) {
        std::ifstream in(target, std::ios::in | std::ios::binary);
        if (!in) return false;
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF) {
            had_bom = true;
            raw.erase(0, 3);
        }
        if (raw.find("\r\n") != std::string::npos)
            newline_seq = "\r\n";
        else if (raw.find('\n') != std::string::npos)
            newline_seq = "\n";

        size_t pos = 0;
        while (pos < raw.size()) {
            size_t nl = raw.find('\n', pos);
            std::string l = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }

        EnsureCollisionSafePresetBackup(target);
    }

    std::vector<bool> wrote(sections.size(), false);
    std::vector<std::string> out_lines;
    out_lines.reserve(lines.size() + sections.size() * 32);
    bool skipping = false;

    auto emit_block = [&](size_t idx) {
        out_lines.push_back(std::string("[") + sections[idx].name + "]");
        for (const auto &kv : sections[idx].pairs)
            out_lines.push_back(kv.first + "=" + kv.second);
        wrote[idx] = true;
    };

    for (const auto &l : lines) {
        std::string t = TrimCopy(l);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            std::string sec = TrimCopy(t.substr(1, t.size() - 2));
            int match_idx = -1;
            for (size_t i = 0; i < sections.size(); ++i) {
                if (sections[i].name && _stricmp(sec.c_str(), sections[i].name) == 0) {
                    match_idx = static_cast<int>(i);
                    break;
                }
            }
            if (match_idx >= 0) {
                if (!wrote[static_cast<size_t>(match_idx)])
                    emit_block(static_cast<size_t>(match_idx));
                skipping = true;
                continue;
            }
            skipping = false;
        }
        if (!skipping)
            out_lines.push_back(l);
    }

    for (size_t i = 0; i < sections.size(); ++i) {
        if (!wrote[i] && sections[i].name) {
            if (!out_lines.empty() && !out_lines.back().empty())
                out_lines.emplace_back("");
            emit_block(i);
        }
    }

    std::string out_bytes;
    if (had_bom) out_bytes.append("\xEF\xBB\xBF", 3);
    for (size_t i = 0; i < out_lines.size(); ++i) {
        out_bytes += out_lines[i];
        out_bytes += newline_seq;
    }

    static std::atomic<uint32_t> s_tmp_seq{ 0 };
    const uint32_t seq = ++s_tmp_seq;
    const std::filesystem::path tmp_path = target.parent_path() /
        (target.filename().wstring() + L"." +
         std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(GetCurrentThreadId()) + L"_" +
         std::to_wstring(GetTickCount64()) + L"_" +
         std::to_wstring(seq) + L".tmp");
    HANDLE hf = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = out_bytes.empty() ? TRUE : WriteFile(hf, out_bytes.data(), static_cast<DWORD>(out_bytes.size()), &written, nullptr);
    if (ok && written == out_bytes.size()) FlushFileBuffers(hf);
    else ok = FALSE;
    CloseHandle(hf);
    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    if (!MoveFileExW(tmp_path.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    if (record_reconcile)
        detail::RecordPresetWrite(path_utf8, target, sections);
    return true;
}

inline bool AtomicUpdateIniSections(const std::string &path_utf8, const std::vector<IniSectionBlock> &sections) {
    return AtomicUpdateIniSectionsImpl(path_utf8, sections, true);
}

inline bool AtomicUpdateIniSection(const std::string &path_utf8, const char *section_name,
                                   const std::vector<std::pair<std::string, std::string>> &pairs) {
    if (!section_name) return false;
    std::vector<IniSectionBlock> blocks;
    blocks.push_back(IniSectionBlock{ section_name, pairs });
    return AtomicUpdateIniSections(path_utf8, blocks);
}

// ReShade 6.8.0 Preset Cache Flush / Reconcile Guard (M6):
// Verified directly from ReShade 6.8.0 source:
//   - runtime::save_current_preset() (runtime_api.cpp:1325) ONLY writes to cached ini_file in RAM
//     and marks _modified = true without flushing to disk; calling it here would trigger a delayed
//     flush_cache() overwrite 1 second later!
//   - ini_file::flush_cache() (ini_file.cpp:223-235, runtime.cpp:949) flushes cached presets at the
//     end of runtime::on_present() after a 1s debounce and overwrites disk whenever disk mtime is
//     within 2s of _modified_at (ini_file.cpp:129-132).
//   - No public ReShade API exposes ini_file::flush_cache(path). Therefore:
//     1. FlushReShadePresetBeforeWrite() intentionally avoids calling save_current_preset() (and is
//        lock-free / deadlock-safe even when invoked under g_cfg_mutex).
//     2. AtomicUpdateIniSections() records written sections + mtime/size; HasPresetPathChanged()
//        (polled in OnReShadePresent on every frame at 1 relaxed atomic load when idle) detects if
//        ReShade's delayed flush_cache() overwrote our add-on sections within 3.5s and atomically
//        merges our sections back onto ReShade's freshly-flushed file (preserving 100% of .fx edits
//        and updating disk mtime so ReShade's next load_cache() reloads our updated sections).
inline void FlushReShadePresetBeforeWrite(reshade::api::effect_runtime *runtime) noexcept {
    (void)runtime;
}

namespace detail {
inline void PollPresetReconcile(const char * /*unused_active_preset*/ = nullptr, bool force_now = false) {
    PresetReconcileState &st = GetPresetReconcileState();
    if (!st.active.load(std::memory_order_acquire))
        return;

    const auto now = std::chrono::steady_clock::now();
    std::vector<PresetReconcileEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.active.load(std::memory_order_relaxed))
            return;
        if (!force_now && (now - st.last_poll_tp) < std::chrono::milliseconds(150))
            return;
        st.last_poll_tp = now;

        st.entries.erase(
            std::remove_if(st.entries.begin(), st.entries.end(),
                [&](const PresetReconcileEntry &e) {
                    return e.sections.empty() ||
                           (now - e.written_tp) >= std::chrono::milliseconds(3500);
                }),
            st.entries.end());
        if (st.entries.empty()) {
            st.active.store(false, std::memory_order_release);
            return;
        }
        snapshot = st.entries;
    }

    struct EntryUpdate {
        std::wstring key;
        std::filesystem::file_time_type prev_mtime{};
        uintmax_t prev_size = 0;
        std::filesystem::file_time_type next_mtime{};
        uintmax_t next_size = 0;
    };
    std::vector<EntryUpdate> updates;
    updates.reserve(snapshot.size());

    for (const auto &entry : snapshot) {
        std::error_code ec_t, ec_s;
        const auto cur_mtime = std::filesystem::last_write_time(entry.target_path, ec_t);
        const auto cur_size  = std::filesystem::file_size(entry.target_path, ec_s);
        if (ec_t || ec_s)
            continue;
        if (cur_mtime == entry.written_mtime && cur_size == entry.written_size)
            continue;

        bool clobbered = false;
        for (const auto &sec : entry.sections) {
            const auto disk_map = ReadIniSectionFromFile(entry.target_path_utf8, sec.name.c_str());
            for (const auto &kv : sec.pairs) {
                auto it = disk_map.find(kv.first);
                if (it == disk_map.end() || it->second != kv.second) {
                    clobbered = true;
                    break;
                }
            }
            if (clobbered)
                break;
        }

        if (clobbered) {
            std::vector<IniSectionBlock> blocks;
            blocks.reserve(entry.sections.size());
            for (const auto &sec : entry.sections)
                blocks.push_back(IniSectionBlock{ sec.name.c_str(), sec.pairs });
            if (AtomicUpdateIniSectionsImpl(entry.target_path_utf8, blocks, false)) {
                // Keep entry active across the full 3.5s window (with refreshed mtime/size)
                // so a second ReShade flush_cache() cannot silently clobber add-on sections.
                std::error_code ec_nt, ec_ns;
                const auto new_mtime = std::filesystem::last_write_time(entry.target_path, ec_nt);
                const auto new_size  = std::filesystem::file_size(entry.target_path, ec_ns);
                updates.push_back(EntryUpdate{
                    entry.key, entry.written_mtime, entry.written_size,
                    ec_nt ? cur_mtime : new_mtime,
                    ec_ns ? cur_size  : new_size
                });
            }
        } else {
            updates.push_back(EntryUpdate{
                entry.key, entry.written_mtime, entry.written_size,
                cur_mtime, cur_size
            });
        }
    }

    if (!updates.empty()) {
        std::lock_guard<std::mutex> lock(st.mutex);
        for (const auto &u : updates) {
            for (auto it = st.entries.begin(); it != st.entries.end(); ++it) {
                if (it->key == u.key &&
                    it->written_mtime == u.prev_mtime &&
                    it->written_size == u.prev_size) {
                    it->written_mtime = u.next_mtime;
                    it->written_size  = u.next_size;
                    break;
                }
            }
        }
        st.active.store(!st.entries.empty(), std::memory_order_release);
    }
}

// Coalesced off-thread atomic INI writer + preset reconciler:
// Moves all CreateFileW / FlushFileBuffers / MoveFileExW(WRITE_THROUGH) / stat work completely
// off the Present/UI/Render threads and outside g_cfg_mutex + ReShade's input->_mutex.
struct AsyncIniSaver {
    struct PendingPresetWrite {
        std::wstring key;
        std::string  path_utf8;
        std::vector<SavedSectionCopy> sections;
        std::chrono::steady_clock::time_point due_tp{};
    };

    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;
    std::atomic<bool> worker_running{ false };
    std::atomic<bool> shutting_down{ false };
    bool stop_requested = false;
    bool in_flight_write = false;
    std::vector<PendingPresetWrite> pending;

    static AsyncIniSaver &Instance() {
        static AsyncIniSaver s;
        return s;
    }

    void EnsureWorkerStartedLocked() {
        if (worker.joinable() || shutting_down.load(std::memory_order_acquire))
            return;
        stop_requested = false;
        worker_running.store(true, std::memory_order_release);
        worker = std::thread([this]() { WorkerLoop(); });
    }

    static bool WriteOnePreset(const PendingPresetWrite &job) {
        if (job.path_utf8.empty() || job.sections.empty())
            return false;
        std::vector<IniSectionBlock> blocks;
        blocks.reserve(job.sections.size());
        for (const auto &s : job.sections)
            blocks.push_back(IniSectionBlock{ s.name.c_str(), s.pairs });
        return AtomicUpdateIniSections(job.path_utf8, blocks);
    }

    void WorkerLoop() {
        for (;;) {
            PendingPresetWrite job{};
            bool has_job = false;
            bool should_reconcile = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                for (;;) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!pending.empty()) {
                        auto earliest = std::min_element(pending.begin(), pending.end(),
                            [](const PendingPresetWrite &a, const PendingPresetWrite &b) {
                                return a.due_tp < b.due_tp;
                            });
                        if (stop_requested || earliest->due_tp <= now) {
                            job = std::move(*earliest);
                            pending.erase(earliest);
                            has_job = true;
                            in_flight_write = true;
                            break;
                        }
                        cv.wait_until(lock, earliest->due_tp);
                        continue;
                    }
                    if (stop_requested) {
                        worker_running.store(false, std::memory_order_release);
                        return;
                    }
                    if (GetPresetReconcileState().active.load(std::memory_order_acquire)) {
                        const auto wake_tp = now + std::chrono::milliseconds(160);
                        if (cv.wait_until(lock, wake_tp) == std::cv_status::timeout) {
                            should_reconcile = true;
                            break;
                        }
                        continue;
                    }
                    cv.wait(lock);
                }
            }

            if (has_job) {
                WriteOnePreset(job);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    in_flight_write = false;
                }
                cv.notify_all();
            } else if (should_reconcile) {
                PollPresetReconcile(nullptr, false);
            }
        }
    }

    void Enqueue(const std::string &path_utf8, const std::vector<IniSectionBlock> &sections, bool coalesce_drag = false) {
        if (path_utf8.empty() || sections.empty())
            return;
        if (shutting_down.load(std::memory_order_acquire)) {
            AtomicUpdateIniSections(path_utf8, sections);
            return;
        }
        const std::wstring key = NormalizePresetPathKey(Utf8ToPath(path_utf8));
        const auto now = std::chrono::steady_clock::now();
        const auto due = coalesce_drag ? (now + std::chrono::milliseconds(150)) : now;
        {
            std::lock_guard<std::mutex> lock(mutex);
            PendingPresetWrite *slot = nullptr;
            for (auto &p : pending) {
                if (p.key == key) {
                    slot = &p;
                    break;
                }
            }
            if (!slot) {
                pending.push_back(PendingPresetWrite{});
                slot = &pending.back();
                slot->key = key;
            }
            slot->path_utf8 = path_utf8;
            slot->sections.clear();
            slot->sections.reserve(sections.size());
            for (const auto &blk : sections) {
                if (blk.name)
                    slot->sections.push_back(SavedSectionCopy{ blk.name, blk.pairs });
            }
            // If an immediate (non-drag) write arrives, never delay it behind an earlier drag deadline.
            if (!coalesce_drag || slot->due_tp.time_since_epoch().count() == 0)
                slot->due_tp = due;
            else
                slot->due_tp = due;
            EnsureWorkerStartedLocked();
        }
        cv.notify_one();
    }

    void WakeImmediateAsync() {
        if (!worker_running.load(std::memory_order_acquire))
            return;
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!pending.empty()) {
                const auto now = std::chrono::steady_clock::now();
                for (auto &p : pending)
                    p.due_tp = now;
                wake = true;
            }
        }
        if (wake)
            cv.notify_one();
    }

    // Call outside g_cfg_mutex & outside Loader Lock (e.g. preset switch, OnDestroyEffectRuntime, OnDestroyDevice).
    void FlushPendingSync() {
        std::vector<PendingPresetWrite> local_jobs;
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!worker.joinable()) {
                local_jobs.swap(pending);
            } else {
                const auto now = std::chrono::steady_clock::now();
                for (auto &p : pending)
                    p.due_tp = now;
                cv.notify_all();
                cv.wait(lock, [this]() { return pending.empty() && !in_flight_write; });
                return;
            }
        }
        for (const auto &job : local_jobs)
            WriteOnePreset(job);
    }

    // Safe clean teardown outside Loader Lock (e.g. OnDestroyDevice).
    void ShutdownAndJoin() {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!worker.joinable()) {
                for (const auto &job : pending)
                    WriteOnePreset(job);
                pending.clear();
                return;
            }
            stop_requested = true;
            const auto now = std::chrono::steady_clock::now();
            for (auto &p : pending)
                p.due_tp = now;
            to_join = std::move(worker);
        }
        cv.notify_all();
        if (to_join.joinable())
            to_join.join();
        worker_running.store(false, std::memory_order_release);
    }

    // Safe Loader-Lock-compliant detach ONLY for DLL_PROCESS_DETACH (never joins under Loader Lock).
    void OnDllProcessDetach() noexcept {
        shutting_down.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex);
        stop_requested = true;
        if (worker.joinable())
            worker.detach();
        worker_running.store(false, std::memory_order_release);
    }
};
} // namespace detail

inline void EnqueueAtomicIniSectionsAsync(const std::string &path_utf8,
                                          const std::vector<IniSectionBlock> &sections,
                                          bool coalesce_drag = false) {
    detail::AsyncIniSaver::Instance().Enqueue(path_utf8, sections, coalesce_drag);
}

inline void EnqueueAtomicIniSectionAsync(const std::string &path_utf8, const char *section_name,
                                         const std::vector<std::pair<std::string, std::string>> &pairs,
                                         bool coalesce_drag = false) {
    if (!section_name) return;
    std::vector<IniSectionBlock> blocks;
    blocks.push_back(IniSectionBlock{ section_name, pairs });
    EnqueueAtomicIniSectionsAsync(path_utf8, blocks, coalesce_drag);
}

inline void WakeAsyncIniSaverImmediate() {
    detail::AsyncIniSaver::Instance().WakeImmediateAsync();
}

inline void FlushAsyncIniSaverSync() {
    detail::AsyncIniSaver::Instance().FlushPendingSync();
}

inline void ShutdownAsyncIniSaver() {
    detail::AsyncIniSaver::Instance().ShutdownAndJoin();
}

inline void OnDllDetachAsyncIniSaver() noexcept {
    detail::AsyncIniSaver::Instance().OnDllProcessDetach();
}

inline std::string GetPresetPathString(reshade::api::effect_runtime *runtime) {
    if (!runtime) return {};
    char buf[1024] = {};
    size_t sz = sizeof(buf);
    runtime->get_current_preset_path(buf, &sz);
    if (buf[0] == '\0') return {};
    return std::string(buf);
}

// Allocation-free preset path change check for per-frame OnReShadePresent hot path.
// Never performs blocking disk I/O while the AsyncIniSaver background thread is running;
// on actual preset switch, flushes pending async saves and forces immediate reconciliation
// before returning true so LoadSettings never reads clobbered or stale preset data.
inline bool HasPresetPathChanged(reshade::api::effect_runtime *runtime, const std::string &loaded_preset_path) {
    bool path_changed = false;
    if (runtime) {
        char buf[1024] = {};
        size_t sz = sizeof(buf);
        runtime->get_current_preset_path(buf, &sz);
        if (buf[0] != '\0') {
            const size_t len = std::strlen(buf);
            path_changed = (len != loaded_preset_path.size()) ||
                           (std::memcmp(buf, loaded_preset_path.data(), len) != 0);
        }
    }
    if (path_changed) {
        detail::AsyncIniSaver::Instance().FlushPendingSync();
        if (detail::GetPresetReconcileState().active.load(std::memory_order_acquire))
            detail::PollPresetReconcile(nullptr, /*force_now=*/true);
        return true;
    }
    if (detail::GetPresetReconcileState().active.load(std::memory_order_acquire) &&
        !detail::AsyncIniSaver::Instance().worker_running.load(std::memory_order_acquire)) {
        detail::PollPresetReconcile(nullptr, false);
    }
    return false;
}

// ============================================================================
// 3. ReShade Screenshot Hotkey Detection
// ============================================================================

struct ScreenshotKeyConfig {
    uint32_t keycode = 0;
    bool     ctrl    = false;
    bool     shift   = false;
    bool     alt     = false;
    bool     force_modifiers = true;
};

inline ScreenshotKeyConfig ParseKeyDataBuffer(const char *buf, size_t len) {
    ScreenshotKeyConfig out{};
    if (!buf || len == 0) return out;
    uint32_t vals[4] = {};
    int idx = 0;
    size_t i = 0;
    while (i < len && idx < 4) {
        while (i < len && (buf[i] == '\0' || buf[i] == ',' || buf[i] == ' ' || buf[i] == '\t')) ++i;
        if (i >= len) break;
        char *endp = nullptr;
        unsigned long v = std::strtoul(buf + i, &endp, 10);
        if (endp == buf + i) break;
        vals[idx++] = static_cast<uint32_t>(v);
        i = static_cast<size_t>(endp - buf);
    }
    out.keycode = vals[0];
    out.ctrl    = (vals[1] != 0);
    out.shift   = (vals[2] != 0);
    out.alt     = (vals[3] != 0);
    return out;
}

inline ScreenshotKeyConfig ReadScreenshotKeyConfig(reshade::api::effect_runtime *runtime) {
    // Match ReShade 6.8.0 runtime::load_config() precedence (runtime-local first, then global)
    // and defaults (KeyScreenshot = VK_SNAPSHOT 0x2C, ForceShortcutModifiers = true).
    ScreenshotKeyConfig cfg{};
    cfg.keycode         = 0x2Cu; // VK_SNAPSHOT (PrintScreen)
    cfg.force_modifiers = true;

    auto try_read_key = [&](reshade::api::effect_runtime *rt, const char *section) -> bool {
        char buf[128] = {};
        size_t sz = sizeof(buf);
        if (reshade::get_config_value(rt, section, "KeyScreenshot", buf, &sz)) {
            const bool prev_force = cfg.force_modifiers;
            cfg = ParseKeyDataBuffer(buf, sz);
            cfg.force_modifiers = prev_force;
            return true;
        }
        return false;
    };

    bool found_key = false;
    if (runtime) found_key = try_read_key(runtime, "INPUT");
    if (!found_key) found_key = try_read_key(nullptr, "INPUT");
    if (!found_key && runtime) found_key = try_read_key(runtime, "SCREENSHOT");
    if (!found_key) try_read_key(nullptr, "SCREENSHOT");

    bool force_mod = true;
    if (runtime && reshade::get_config_value(runtime, "INPUT", "ForceShortcutModifiers", force_mod))
        cfg.force_modifiers = force_mod;
    else if (reshade::get_config_value(nullptr, "INPUT", "ForceShortcutModifiers", force_mod))
        cfg.force_modifiers = force_mod;
    return cfg;
}

inline bool ReadReShadeScreenshotBool(reshade::api::effect_runtime *runtime, const char *key, bool default_val = false) {
    bool val = default_val;
    if (runtime && reshade::get_config_value(runtime, "SCREENSHOT", key, val))
        return val;
    if (reshade::get_config_value(nullptr, "SCREENSHOT", key, val))
        return val;
    return default_val;
}

inline bool ReadReShadeFileNamingCountOnly(reshade::api::effect_runtime *runtime) {
    char buf[256] = {};
    size_t sz = sizeof(buf);
    bool found = false;
    if (runtime)
        found = reshade::get_config_value(runtime, "SCREENSHOT", "FileNaming", buf, &sz);
    if (!found) {
        sz = sizeof(buf);
        found = reshade::get_config_value(nullptr, "SCREENSHOT", "FileNaming", buf, &sz);
    }
    if (!found || sz == 0 || buf[0] == '\0')
        return false;
    const size_t usable = (std::min)(sz, sizeof(buf));
    std::string naming;
    naming.reserve(usable);
    for (size_t i = 0; i < usable; ++i)
        naming.push_back(buf[i] == '\0' ? ',' : buf[i]);
    return (naming.find("%Count%") != std::string::npos) &&
           (naming.find("%Time%") == std::string::npos) &&
           (naming.find("%Second%") == std::string::npos);
}

inline bool IsScreenshotHotkeyPressed(reshade::api::effect_runtime *runtime) {
    if (!runtime) return false;
    const ScreenshotKeyConfig sk = ReadScreenshotKeyConfig(runtime);
    if (sk.keycode == 0) return false;
    if (!runtime->is_key_pressed(sk.keycode)) return false;

    const bool ctrl_down  = runtime->is_key_down(VK_CONTROL);
    const bool shift_down = runtime->is_key_down(VK_SHIFT);
    const bool alt_down   = runtime->is_key_down(VK_MENU);

    if (sk.force_modifiers)
        return (ctrl_down == sk.ctrl) && (shift_down == sk.shift) && (alt_down == sk.alt);
    return (!sk.ctrl || ctrl_down) && (!sk.shift || shift_down) && (!sk.alt || alt_down);
}

inline bool HasActiveFxTechniques(reshade::api::effect_runtime *runtime) {
    if (!runtime || !runtime->get_effects_state())
        return false;
    bool any_enabled = false;
    runtime->enumerate_techniques(nullptr,
        [](reshade::api::effect_runtime *rt, reshade::api::effect_technique tech, void *ud) {
            auto *flag = static_cast<bool *>(ud);
            if (!(*flag) && rt && rt->get_technique_state(tech))
                *flag = true;
        }, &any_enabled);
    return any_enabled;
}

#ifdef IMGUI_VERSION
// ============================================================================
// 3b. Deferred Clean-Frame Screenshot Controller (Official ReShade 6.8 + ImGui 19250)
// ============================================================================
// Solves Pre-FG / Before-HUD / 2x-4x MFG screenshot boost leaks at the root:
//   - On Present P_a (keypress): registers a zero-vertex addon_event::reshade_overlay
//     callback that triggers ImGui::BeginDragDropSource(SourceExtern | SourceNoPreviewTooltip)
//     + EndDragDropSource(), setting ImGui::IsAnyItemActive() == true on P_a so ReShade sets
//     _ignore_shortcuts = true and skips arming _should_save_screenshot for boosted Present P_b.
//   - Works for every ReShade screenshot hotkey (Numpad, PrintScreen, F11/F12, modifiers, mouse)
//     with zero ImGui windows, zero draw vertices, and 0.000 ms steady-state cost (unregisters
//     automatically once ImGui::NewFrame() clears ActiveId two frames later).
//   - If a user is already typing in an InputText or dragging a widget (IsAnyItemActive() or
//     GetDragDropPayload() already set on entry), cancels the capture cleanly.
//   - If reshade_overlay does not run on P_a (VR/headless/offline non-GUI host), automatically
//     falls back to ImmediateFallbackPb so ReShade saves on P_b natively with zero duplicate shots.

enum class DeferredShotStage : int {
    Idle                 = 0,
    ArmingSuppressPa     = 1,
    WaitingForCleanFrame = 2,
    ImmediateFallbackPb  = 3,
    StandardVerifyPa     = 4
};

struct DeferredScreenshotController {
    using OverlayCallback = void(*)(reshade::api::effect_runtime *);

    static constexpr int kMaxWaitPresents  = 32;
    static constexpr int kMaxDrainPresents = 6;
    static constexpr int kMaxFallbackAge   = 6;

    std::atomic<int>  stage{ static_cast<int>(DeferredShotStage::Idle) };
    std::atomic<bool> clean_slot_dispatched{ false };
    std::atomic<bool> overlay_registered{ false };
    std::atomic<bool> overlay_ran_this_present{ false };
    std::atomic<bool> need_active_id_drain{ false };
    std::atomic<bool> suppress_on_next_overlay{ false };
    std::atomic<bool> hide_cursor_next_overlay{ false };
    std::atomic<int>  drain_presents{ 0 };
    std::atomic<int>  wait_presents{ 0 };
    std::atomic<bool> active_this_present_pb{ false };
    std::atomic<bool> overlay_open{ false };

    std::atomic<bool> pending_before_fx_shot{ false };
    std::atomic<bool> pending_after_fx_shot{ false };
    std::atomic<bool> pending_after_fx_save_before{ false };
    std::atomic<bool> pending_overlay_shot{ false };

    // Lock-free 500ms-TTL cache of KeyScreenshot + ForceShortcutModifiers + FileNaming %Count%-only flag
    // (eliminates up to 5 ReShade INI lookups per Present at 240 Hz).
    std::atomic<uint64_t> hotkey_cache_packed{ 0 };
    std::atomic<int64_t>  hotkey_cache_ms{ 0 };

    std::mutex  seq_mutex;
    std::time_t last_shot_sec         = 0;
    uint32_t    active_shot_seq       = 1;
    uint32_t    session_shot_seq      = 0;
    bool        active_shot_force_seq = false;

    DeferredShotStage Stage() const noexcept {
        return static_cast<DeferredShotStage>(stage.load(std::memory_order_acquire));
    }

    bool IsCaptureActive() const noexcept {
        return Stage() != DeferredShotStage::Idle;
    }

    bool IsWaitingForClean() const noexcept {
        return Stage() == DeferredShotStage::WaitingForCleanFrame;
    }

    bool IsImmediateFallback() const noexcept {
        return Stage() == DeferredShotStage::ImmediateFallbackPb;
    }

    bool CanArmNewCapture() const noexcept {
        if (Stage() != DeferredShotStage::Idle)
            return false;
        // Wait until #SourceExtern ActiveId has completely drained across NewFrame() before arming a new shot,
        // preventing 2-frame repeat taps from mistaking our own #SourceExtern for user typing and deadlocking Home.
        if (need_active_id_drain.load(std::memory_order_acquire))
            return false;
        return true;
    }

    void InvalidateHotkeyCache() noexcept {
        hotkey_cache_ms.store(0, std::memory_order_release);
    }

    void RefreshConfigCacheIfNeeded(reshade::api::effect_runtime *runtime) {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() | 1ll;
        const int64_t prev_ms = hotkey_cache_ms.load(std::memory_order_acquire);
        if (prev_ms != 0 && (now_ms - prev_ms) >= 0 && (now_ms - prev_ms) < 500)
            return;

        const ScreenshotKeyConfig sk = ReadScreenshotKeyConfig(runtime);
        const bool count_only = ReadReShadeFileNamingCountOnly(runtime);
        uint64_t packed = static_cast<uint64_t>(sk.keycode);
        if (sk.ctrl)            packed |= (1ull << 32u);
        if (sk.shift)           packed |= (1ull << 33u);
        if (sk.alt)             packed |= (1ull << 34u);
        if (sk.force_modifiers) packed |= (1ull << 35u);
        if (count_only)         packed |= (1ull << 36u);

        hotkey_cache_packed.store(packed, std::memory_order_release);
        hotkey_cache_ms.store(now_ms, std::memory_order_release);
    }

    bool IsHotkeyPressedCached(reshade::api::effect_runtime *runtime) {
        if (!runtime) return false;
        RefreshConfigCacheIfNeeded(runtime);
        const uint64_t packed = hotkey_cache_packed.load(std::memory_order_acquire);
        const uint32_t keycode = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
        if (keycode == 0u) return false;
        if (!runtime->is_key_pressed(keycode)) return false;

        const bool ctrl  = ((packed >> 32u) & 1ull) != 0ull;
        const bool shift = ((packed >> 33u) & 1ull) != 0ull;
        const bool alt   = ((packed >> 34u) & 1ull) != 0ull;
        const bool force = ((packed >> 35u) & 1ull) != 0ull;

        const bool ctrl_down  = runtime->is_key_down(VK_CONTROL);
        const bool shift_down = runtime->is_key_down(VK_SHIFT);
        const bool alt_down   = runtime->is_key_down(VK_MENU);

        if (force)
            return (ctrl_down == ctrl) && (shift_down == shift) && (alt_down == alt);
        return (!ctrl || ctrl_down) && (!shift || shift_down) && (!alt || alt_down);
    }

    // Gate strictly on post-verification stages (never during ArmingSuppressPa or StandardVerifyPa
    // before OnOverlayTick confirms the user is not typing in an active ImGui InputText).
    bool TryClaimCleanSlotCapture() noexcept {
        const DeferredShotStage st = Stage();
        if (st != DeferredShotStage::WaitingForCleanFrame &&
            st != DeferredShotStage::ImmediateFallbackPb)
            return false;
        return !clean_slot_dispatched.exchange(true, std::memory_order_acq_rel);
    }

    void ReleaseCleanSlotClaim() noexcept {
        clean_slot_dispatched.store(false, std::memory_order_release);
    }

    void EnsureOverlayRegistered(OverlayCallback cb) {
        if (!cb) return;
        if (!overlay_registered.exchange(true, std::memory_order_acq_rel))
            reshade::register_event<reshade::addon_event::reshade_overlay>(cb);
    }

    void EnsureOverlayUnregistered(OverlayCallback cb) {
        if (!cb) return;
        if (overlay_registered.exchange(false, std::memory_order_acq_rel))
            reshade::unregister_event<reshade::addon_event::reshade_overlay>(cb);
    }

    // Call from OnInitEffectRuntime so a post-resize runtime resumes draining a preserved
    // #SourceExtern ActiveId before draw_gui() can deadlock the Home overlay key.
    void EnsureOverlayRegisteredIfDraining(OverlayCallback cb) {
        if (need_active_id_drain.load(std::memory_order_acquire))
            EnsureOverlayRegistered(cb);
    }

    // Request hiding ImGui's software mouse cursor on the next draw_gui() (P_clean with SaveOverlayShot=1).
    void SetHideCursorOnNextOverlay(bool hide, OverlayCallback cb = nullptr) {
        hide_cursor_next_overlay.store(hide, std::memory_order_release);
        if (hide && cb)
            EnsureOverlayRegistered(cb);
    }

    // Call from OnPresent while IsWaitingForClean() if KeyScreenshot is tapped again on P_c..P_clean.
    // Arms a fresh 1-frame SourceExtern suppression without modifying stage, wait_presents, or clean_slot_dispatched.
    void SuppressDuplicatePressPa(OverlayCallback cb) {
        const DeferredShotStage st = Stage();
        if (st == DeferredShotStage::ArmingSuppressPa || st == DeferredShotStage::StandardVerifyPa)
            return;
        suppress_on_next_overlay.store(true, std::memory_order_release);
        need_active_id_drain.store(true, std::memory_order_release);
        drain_presents.store(0, std::memory_order_release);
        EnsureOverlayRegistered(cb);
    }

    // Call from OnPresent (BEFORE runtime::on_present) when KeyScreenshot is pressed in Pre-FG / Before-HUD mode.
    void ArmDeferred(OverlayCallback cb) {
        clean_slot_dispatched.store(false, std::memory_order_release);
        overlay_ran_this_present.store(false, std::memory_order_release);
        suppress_on_next_overlay.store(false, std::memory_order_release);
        hide_cursor_next_overlay.store(false, std::memory_order_release);
        wait_presents.store(0, std::memory_order_release);
        active_this_present_pb.store(false, std::memory_order_release);
        pending_before_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_save_before.store(false, std::memory_order_release);
        pending_overlay_shot.store(false, std::memory_order_release);
        stage.store(static_cast<int>(DeferredShotStage::ArmingSuppressPa), std::memory_order_release);
        EnsureOverlayRegistered(cb);
    }

    // Call from OnPresent when KeyScreenshot is pressed in Standard mode: verifies !IsAnyItemActive()
    // during draw_gui() on P_a (without suppressing ReShade) before skipping Standard boost on P_b.
    void ArmImmediateStandardChecked(OverlayCallback cb) {
        clean_slot_dispatched.store(false, std::memory_order_release);
        overlay_ran_this_present.store(false, std::memory_order_release);
        suppress_on_next_overlay.store(false, std::memory_order_release);
        hide_cursor_next_overlay.store(false, std::memory_order_release);
        wait_presents.store(0, std::memory_order_release);
        active_this_present_pb.store(false, std::memory_order_release);
        pending_before_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_save_before.store(false, std::memory_order_release);
        pending_overlay_shot.store(false, std::memory_order_release);
        stage.store(static_cast<int>(DeferredShotStage::StandardVerifyPa), std::memory_order_release);
        EnsureOverlayRegistered(cb);
    }

    // Unchecked immediate standard fallback (retained for headless / non-GUI callers).
    void ArmImmediateStandard() {
        clean_slot_dispatched.store(false, std::memory_order_release);
        overlay_ran_this_present.store(false, std::memory_order_release);
        suppress_on_next_overlay.store(false, std::memory_order_release);
        hide_cursor_next_overlay.store(false, std::memory_order_release);
        wait_presents.store(0, std::memory_order_release);
        active_this_present_pb.store(false, std::memory_order_release);
        pending_before_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_save_before.store(false, std::memory_order_release);
        pending_overlay_shot.store(false, std::memory_order_release);
        stage.store(static_cast<int>(DeferredShotStage::ImmediateFallbackPb), std::memory_order_release);
    }

    // Call inside the dynamically registered addon_event::reshade_overlay callback during draw_gui().
    void OnOverlayTick() {
        if (hide_cursor_next_overlay.exchange(false, std::memory_order_acq_rel)) {
            // ABI-safe cursor hide across ReShade 6.8.0 (ImGui 19250) and 6.9.1 (19250 compat + 19310 native):
            // ReShade 6.9.1's 19250 compat GetIO() returns a one-way static copy of imgui_io_19250, so
            // mutating ImGui::GetIO().MouseDrawCursor is silently discarded on 6.9.1. SetMouseCursor is a
            // direct function-table passthrough and ImGui::Render() checks g.MouseCursor != ImGuiMouseCursor_None
            // (-1 in both 1.92.5 and 1.93.1), auto-resetting to Arrow on the next NewFrame().
            ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        }

        // Read-only WantTextInput is verified ABI-safe on 6.8.0 (native 19250), 6.9.1 (19250 compat thunk
        // copies old_io.WantTextInput = new_io.WantTextInput), and 6.9.1 (native 19310). Covers ReShade's
        // HLSL Code Editor focus where WantTextInput == true without IsAnyItemActive().
        const bool user_typing_or_dragging =
            ImGui::IsAnyItemActive() ||
            ImGui::GetDragDropPayload() != nullptr ||
            ImGui::GetIO().WantTextInput;

        const DeferredShotStage st = Stage();
        if (st == DeferredShotStage::ArmingSuppressPa) {
            overlay_ran_this_present.store(true, std::memory_order_release);
            suppress_on_next_overlay.store(false, std::memory_order_release);
            // Respect active ImGui InputText / slider / drag-drop / Code Editor: never hijack while typing.
            // Preserve need_active_id_drain so any prior #SourceExtern ActiveId still drains cleanly.
            if (user_typing_or_dragging) {
                stage.store(static_cast<int>(DeferredShotStage::Idle), std::memory_order_release);
                clean_slot_dispatched.store(false, std::memory_order_release);
                if (need_active_id_drain.load(std::memory_order_acquire)) {
                    const int dp = drain_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
                    if (!ImGui::IsAnyItemActive() || dp >= kMaxDrainPresents)
                        need_active_id_drain.store(false, std::memory_order_release);
                }
                return;
            }
            if (ImGui::BeginDragDropSource(
                    ImGuiDragDropFlags_SourceExtern |
                    ImGuiDragDropFlags_SourceNoPreviewTooltip |
                    ImGuiDragDropFlags_PayloadAutoExpire)) {
                ImGui::EndDragDropSource();
            }
            if (ImGui::IsAnyItemActive()) {
                need_active_id_drain.store(true, std::memory_order_release);
                drain_presents.store(0, std::memory_order_release);
                wait_presents.store(0, std::memory_order_release);
                stage.store(static_cast<int>(DeferredShotStage::WaitingForCleanFrame), std::memory_order_release);
            } else {
                stage.store(static_cast<int>(DeferredShotStage::ImmediateFallbackPb), std::memory_order_release);
            }
            return;
        }

        if (st == DeferredShotStage::StandardVerifyPa) {
            overlay_ran_this_present.store(true, std::memory_order_release);
            suppress_on_next_overlay.store(false, std::memory_order_release);
            if (user_typing_or_dragging) {
                stage.store(static_cast<int>(DeferredShotStage::Idle), std::memory_order_release);
                clean_slot_dispatched.store(false, std::memory_order_release);
            } else {
                // Do NOT suppress ReShade in Standard mode; proceed to skip Standard boost on Present P_b.
                wait_presents.store(0, std::memory_order_release);
                stage.store(static_cast<int>(DeferredShotStage::ImmediateFallbackPb), std::memory_order_release);
            }
            if (need_active_id_drain.load(std::memory_order_acquire)) {
                const int dp = drain_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (!ImGui::IsAnyItemActive() || dp >= kMaxDrainPresents)
                    need_active_id_drain.store(false, std::memory_order_release);
            }
            return;
        }

        if (suppress_on_next_overlay.exchange(false, std::memory_order_acq_rel)) {
            // Rapid duplicate KeyScreenshot suppression while WaitingForCleanFrame (or on P_clean):
            // re-arms #SourceExtern without touching stage, wait_presents, or clean_slot_dispatched.
            if (!user_typing_or_dragging) {
                if (ImGui::BeginDragDropSource(
                        ImGuiDragDropFlags_SourceExtern |
                        ImGuiDragDropFlags_SourceNoPreviewTooltip |
                        ImGuiDragDropFlags_PayloadAutoExpire)) {
                    ImGui::EndDragDropSource();
                }
            }
            if (ImGui::IsAnyItemActive()) {
                need_active_id_drain.store(true, std::memory_order_release);
                drain_presents.store(0, std::memory_order_release);
            } else {
                need_active_id_drain.store(false, std::memory_order_release);
            }
            return;
        }

        if (need_active_id_drain.load(std::memory_order_acquire)) {
            const int dp = drain_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (!ImGui::IsAnyItemActive() || dp >= kMaxDrainPresents)
                need_active_id_drain.store(false, std::memory_order_release);
        }
    }

    void CompleteCapture() noexcept {
        stage.store(static_cast<int>(DeferredShotStage::Idle), std::memory_order_release);
        clean_slot_dispatched.store(false, std::memory_order_release);
        wait_presents.store(0, std::memory_order_release);
        active_this_present_pb.store(false, std::memory_order_release);
    }

    // Call from OnReShadePresent (AFTER runtime::on_present() has finished effects, draw_gui(), and shortcut checks).
    void OnReShadePresentEnd(OverlayCallback cb) {
        const DeferredShotStage st = Stage();
        if (st == DeferredShotStage::ArmingSuppressPa || st == DeferredShotStage::StandardVerifyPa) {
            if (!overlay_ran_this_present.load(std::memory_order_acquire)) {
                // Headless / VR / non-GUI host: reshade_overlay did not run on P_a, so ReShade armed its own
                // P_b capture. Fall back to ImmediateFallbackPb and never call runtime->save_screenshot ourselves.
                wait_presents.store(0, std::memory_order_release);
                stage.store(static_cast<int>(DeferredShotStage::ImmediateFallbackPb), std::memory_order_release);
            }
        } else if (st == DeferredShotStage::ImmediateFallbackPb) {
            if (active_this_present_pb.exchange(false, std::memory_order_acq_rel)) {
                CompleteCapture();
            } else {
                const int age = wait_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (age > kMaxFallbackAge)
                    CompleteCapture();
            }
        }

        if (suppress_on_next_overlay.exchange(false, std::memory_order_acq_rel)) {
            // Headless host skipped draw_gui() on this Present; avoid holding overlay registration forever.
            if (drain_presents.load(std::memory_order_acquire) == 0)
                need_active_id_drain.store(false, std::memory_order_release);
        }
        hide_cursor_next_overlay.store(false, std::memory_order_release);

        const DeferredShotStage cur_st = Stage();
        if (!need_active_id_drain.load(std::memory_order_acquire) &&
            !suppress_on_next_overlay.load(std::memory_order_acquire) &&
            !hide_cursor_next_overlay.load(std::memory_order_acquire) &&
            cur_st != DeferredShotStage::ArmingSuppressPa &&
            cur_st != DeferredShotStage::StandardVerifyPa) {
            EnsureOverlayUnregistered(cb);
        }
    }

    // Call from OnDestroyEffectRuntime (resize / Alt-Tab / DPI change): cancels active capture & pending_*
    // flags, but PRESERVES need_active_id_drain and keeps reshade_overlay registered while draining so
    // post-resize OnOverlayTick() clears stale _imgui_context->ActiveId without deadlocking the Home key.
    void OnRuntimeReset(OverlayCallback cb = nullptr) {
        CompleteCapture();
        overlay_open.store(false, std::memory_order_release);
        overlay_ran_this_present.store(false, std::memory_order_release);
        suppress_on_next_overlay.store(false, std::memory_order_release);
        hide_cursor_next_overlay.store(false, std::memory_order_release);
        pending_before_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_save_before.store(false, std::memory_order_release);
        pending_overlay_shot.store(false, std::memory_order_release);
        drain_presents.store(0, std::memory_order_release);
        if (need_active_id_drain.load(std::memory_order_acquire)) {
            if (cb) EnsureOverlayRegistered(cb);
        } else {
            if (cb) EnsureOverlayUnregistered(cb);
        }
    }

    // Unconditional teardown for DLL_PROCESS_DETACH / full shutdown only.
    void CancelAndUnregister(OverlayCallback cb) {
        CompleteCapture();
        overlay_open.store(false, std::memory_order_release);
        overlay_ran_this_present.store(false, std::memory_order_release);
        need_active_id_drain.store(false, std::memory_order_release);
        suppress_on_next_overlay.store(false, std::memory_order_release);
        hide_cursor_next_overlay.store(false, std::memory_order_release);
        drain_presents.store(0, std::memory_order_release);
        pending_before_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_shot.store(false, std::memory_order_release);
        pending_after_fx_save_before.store(false, std::memory_order_release);
        pending_overlay_shot.store(false, std::memory_order_release);
        EnsureOverlayUnregistered(cb);
    }

    // Call once per P_clean save so Before / After / Overlay share the same sequence index.
    // If [SCREENSHOT] FileNaming uses %Count% without %Time%/%Second% (e.g. %AppName%_%Count%),
    // increments a session-monotonic sequence so deferred captures never overwrite _0.png;
    // otherwise preserves exact stock ReShade filenames on 1st shot per second and suffixes same-second repeats.
    void BeginShotSequence(reshade::api::effect_runtime *runtime = nullptr) {
        bool count_only = false;
        if (runtime) {
            RefreshConfigCacheIfNeeded(runtime);
            count_only = ((hotkey_cache_packed.load(std::memory_order_acquire) >> 36u) & 1ull) != 0ull;
        }
        std::lock_guard<std::mutex> lock(seq_mutex);
        const std::time_t now = std::time(nullptr);
        if (count_only) {
            ++session_shot_seq;
            active_shot_seq       = session_shot_seq;
            active_shot_force_seq = true;
        } else {
            active_shot_force_seq = false;
            if (now == last_shot_sec && last_shot_sec != 0)
                ++active_shot_seq;
            else {
                last_shot_sec   = now;
                active_shot_seq = 1u;
            }
        }
    }

    const char *FormatDeferredPostfix(const char *base_postfix, char *buf, size_t buf_sz) {
        uint32_t seq = 1u;
        bool force_seq = false;
        {
            std::lock_guard<std::mutex> lock(seq_mutex);
            seq = active_shot_seq;
            force_seq = active_shot_force_seq;
        }
        if (!force_seq && seq <= 1u)
            return base_postfix;
        if (!buf || buf_sz == 0)
            return base_postfix;
        if (base_postfix && base_postfix[0])
            std::snprintf(buf, buf_sz, "%s %u", base_postfix, seq);
        else
            std::snprintf(buf, buf_sz, "%u", seq);
        return buf;
    }
};
#endif // IMGUI_VERSION

// ============================================================================
// 4. HDR Format, Swapchain Input Mode & D3D12 Typed-UAV Capability Helpers
// ============================================================================

inline reshade::api::format NormalizeColorViewFormat(reshade::api::format fmt) {
    using reshade::api::format;
    switch (fmt) {
    case format::r10g10b10a2_typeless:   return format::r10g10b10a2_unorm;
    case format::r16g16b16a16_typeless:  return format::r16g16b16a16_float;
    case format::r8g8b8a8_typeless:      return format::r8g8b8a8_unorm;
    case format::b8g8r8a8_typeless:      return format::b8g8r8a8_unorm;
    default:                             return fmt;
    }
}

inline bool IsSwapchainHdrFormat(reshade::api::format fmt) {
    using reshade::api::format;
    switch (NormalizeColorViewFormat(fmt)) {
    case format::r10g10b10a2_unorm:
    case format::r16g16b16a16_float:
        return true;
    default:
        return false;
    }
}

// Return values match HLSL APL_MODE_* constants:
//   0 = APL_MODE_SCRGB   (Windows Linear HDR / scRGB)
//   1 = APL_MODE_PQ      (HDR10 PQ / ST.2084)
//   2 = APL_MODE_SDR     (SDR / unsupported 8-bit format)
//   3 = APL_MODE_UNKNOWN (HLG / unknown)
// hdr_signal_mode matches EotfConfig::hdr_input_mode:
//   0 = Automatic, 1 = Force HDR10 (PQ), 2 = Force Windows Linear HDR (scRGB)
inline int DetectSwapchainInputMode(reshade::api::color_space cs, reshade::api::format fmt, int hdr_signal_mode = 0) {
    using reshade::api::color_space;
    using reshade::api::format;
    if (hdr_signal_mode == 1) return 1; // Force APL_MODE_PQ
    if (hdr_signal_mode == 2) return 0; // Force APL_MODE_SCRGB

    if (cs == color_space::srgb)      return 2; // SDR (srgb_nonlinear)
    if (cs == color_space::hdr10_hlg) return 3; // Unsupported HLG

    const format nf = NormalizeColorViewFormat(fmt);
    if (!IsSwapchainHdrFormat(nf))    return 2; // 8-bit SDR / non-HDR buffer format

    // Automatic (0): check explicit hdr10_pq BEFORE FP16 format fallback so RenoDX PQ-in-FP16
    // proxies decode as PQ rather than linear scRGB; fall back to format when color_space == unknown.
    if (cs == color_space::hdr10_pq)      return 1; // APL_MODE_PQ
    if (nf == format::r16g16b16a16_float) return 0; // APL_MODE_SCRGB (extended_srgb_linear / unknown)
    if (nf == format::r10g10b10a2_unorm)  return 1; // APL_MODE_PQ (hdr10_pq / unknown)
    if (cs == color_space::scrgb)         return 0; // APL_MODE_SCRGB
    return 3; // Unknown / inactive
}

inline bool CheckD3D12TypedUavLoadSupport(reshade::api::device *dev) {
    if (!dev || dev->get_api() != reshade::api::device_api::d3d12)
        return false;
    auto *d12 = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (!d12)
        return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    if (FAILED(d12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))))
        return false;
    if (!opts.TypedUAVLoadAdditionalFormats)
        return false;
    auto check_fmt = [&](DXGI_FORMAT dxgi_fmt) -> bool {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = dxgi_fmt;
        if (FAILED(d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))))
            return false;
        return (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 &&
               (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
    };
    return check_fmt(DXGI_FORMAT_R10G10B10A2_UNORM) &&
           check_fmt(DXGI_FORMAT_R16G16B16A16_FLOAT);
}

// ============================================================================
// 5. EOTF Section Modification & Reset Helpers
// ============================================================================

inline bool IsEotfPerAplModified(const EotfConfig &c) {
    return c.enable_per_apl_boost_strength != kEotfBaseDefaults.enable_per_apl_boost_strength ||
           std::fabs(c.per_apl_03  - kEotfBaseDefaults.per_apl_03)  > 1e-4f ||
           std::fabs(c.per_apl_05  - kEotfBaseDefaults.per_apl_05)  > 1e-4f ||
           std::fabs(c.per_apl_07  - kEotfBaseDefaults.per_apl_07)  > 1e-4f ||
           std::fabs(c.per_apl_10  - kEotfBaseDefaults.per_apl_10)  > 1e-4f ||
           std::fabs(c.per_apl_14  - kEotfBaseDefaults.per_apl_14)  > 1e-4f ||
           std::fabs(c.per_apl_18  - kEotfBaseDefaults.per_apl_18)  > 1e-4f ||
           std::fabs(c.per_apl_22  - kEotfBaseDefaults.per_apl_22)  > 1e-4f ||
           std::fabs(c.per_apl_25  - kEotfBaseDefaults.per_apl_25)  > 1e-4f ||
           std::fabs(c.per_apl_35  - kEotfBaseDefaults.per_apl_35)  > 1e-4f ||
           std::fabs(c.per_apl_50  - kEotfBaseDefaults.per_apl_50)  > 1e-4f ||
           std::fabs(c.per_apl_75  - kEotfBaseDefaults.per_apl_75)  > 1e-4f ||
           std::fabs(c.per_apl_100 - kEotfBaseDefaults.per_apl_100) > 1e-4f;
}

inline void ResetEotfPerApl(EotfConfig &c) {
    c.enable_per_apl_boost_strength = kEotfBaseDefaults.enable_per_apl_boost_strength;
    c.per_apl_03  = kEotfBaseDefaults.per_apl_03;
    c.per_apl_05  = kEotfBaseDefaults.per_apl_05;
    c.per_apl_07  = kEotfBaseDefaults.per_apl_07;
    c.per_apl_10  = kEotfBaseDefaults.per_apl_10;
    c.per_apl_14  = kEotfBaseDefaults.per_apl_14;
    c.per_apl_18  = kEotfBaseDefaults.per_apl_18;
    c.per_apl_22  = kEotfBaseDefaults.per_apl_22;
    c.per_apl_25  = kEotfBaseDefaults.per_apl_25;
    c.per_apl_35  = kEotfBaseDefaults.per_apl_35;
    c.per_apl_50  = kEotfBaseDefaults.per_apl_50;
    c.per_apl_75  = kEotfBaseDefaults.per_apl_75;
    c.per_apl_100 = kEotfBaseDefaults.per_apl_100;
}

inline bool IsEotfSharpenModified(const EotfConfig &c) {
    return c.enable_neural_sharpen != kEotfBaseDefaults.enable_neural_sharpen ||
           std::fabs(c.neural_sharpen_intensity - kEotfBaseDefaults.neural_sharpen_intensity) > 1e-4f ||
           std::fabs(c.neural_sharpen_motion_boost - kEotfBaseDefaults.neural_sharpen_motion_boost) > 1e-4f;
}

inline void ResetEotfSharpen(EotfConfig &c) {
    c.enable_neural_sharpen       = kEotfBaseDefaults.enable_neural_sharpen;
    c.neural_sharpen_intensity    = kEotfBaseDefaults.neural_sharpen_intensity;
    c.neural_sharpen_motion_boost = kEotfBaseDefaults.neural_sharpen_motion_boost;
}

inline bool IsEotfToolsModified(const EotfConfig &c) {
    return c.enable_split_screen_compare != kEotfBaseDefaults.enable_split_screen_compare ||
           std::fabs(c.split_screen_position - kEotfBaseDefaults.split_screen_position) > 1e-4f ||
           c.show_osd != kEotfBaseDefaults.show_osd ||
           std::fabs(c.osd_brightness - kEotfBaseDefaults.osd_brightness) > 1e-4f;
}

inline void ResetEotfTools(EotfConfig &c) {
    c.enable_split_screen_compare = kEotfBaseDefaults.enable_split_screen_compare;
    c.split_screen_position       = kEotfBaseDefaults.split_screen_position;
    c.show_osd                    = kEotfBaseDefaults.show_osd;
    c.osd_brightness              = kEotfBaseDefaults.osd_brightness;
}

inline bool IsEotfAdvModified(const EotfConfig &c) {
    return std::fabs(c.near_black_lift_range_nits - kEotfBaseDefaults.near_black_lift_range_nits) > 1e-3f ||
           std::fabs(c.color_preserving_boost_knee - kEotfBaseDefaults.color_preserving_boost_knee) > 1e-4f ||
           std::fabs(c.boost_roll_off_shape - kEotfBaseDefaults.boost_roll_off_shape) > 1e-4f ||
           std::fabs(c.transition_speed - kEotfBaseDefaults.transition_speed) > 1e-4f ||
           std::fabs(c.transition_fall_scale - kEotfBaseDefaults.transition_fall_scale) > 1e-4f ||
           c.apl_measurement_rate != kEotfBaseDefaults.apl_measurement_rate ||
           std::fabs(c.compensation_freeze_apl_pct - kEotfBaseDefaults.compensation_freeze_apl_pct) > 1e-3f ||
           std::fabs(c.apl_reference_white_nits - kEotfBaseDefaults.apl_reference_white_nits) > 1e-2f;
}

inline void ResetEotfAdv(EotfConfig &c) {
    c.near_black_lift_range_nits  = kEotfBaseDefaults.near_black_lift_range_nits;
    c.color_preserving_boost_knee = kEotfBaseDefaults.color_preserving_boost_knee;
    c.boost_roll_off_shape        = kEotfBaseDefaults.boost_roll_off_shape;
    c.transition_speed            = kEotfBaseDefaults.transition_speed;
    c.transition_fall_scale       = kEotfBaseDefaults.transition_fall_scale;
    c.apl_measurement_rate        = kEotfBaseDefaults.apl_measurement_rate;
    c.compensation_freeze_apl_pct = kEotfBaseDefaults.compensation_freeze_apl_pct;
    c.apl_reference_white_nits    = kEotfBaseDefaults.apl_reference_white_nits;
}

inline const char *GetKeyName(int keycode) {
    if (keycode <= 0 || keycode >= 256) return "";
    static const char *kKeyNames[256] = {
        "", "Left Mouse", "Right Mouse", "Cancel", "Middle Mouse", "X1 Mouse", "X2 Mouse", "", "Backspace", "Tab", "", "", "Clear", "Enter", "", "",
        "Shift", "Control", "Alt", "Pause", "Caps Lock", "", "", "", "", "", "", "Escape", "", "", "", "",
        "Space", "Page Up", "Page Down", "End", "Home", "Left Arrow", "Up Arrow", "Right Arrow", "Down Arrow", "Select", "", "", "Print Screen", "Insert", "Delete", "Help",
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "", "", "", "", "", "",
        "", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O",
        "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "Left Win", "Right Win", "Apps", "", "Sleep",
        "Numpad 0", "Numpad 1", "Numpad 2", "Numpad 3", "Numpad 4", "Numpad 5", "Numpad 6", "Numpad 7", "Numpad 8", "Numpad 9", "Numpad *", "Numpad +", "", "Numpad -", "Numpad .", "Numpad /",
        "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12", "F13", "F14", "F15", "F16",
        "F17", "F18", "F19", "F20", "F21", "F22", "F23", "F24", "", "", "", "", "", "", "", "",
        "Num Lock", "Scroll Lock", "", "", "", "", "", "", "", "", "", "", "", "", "", "",
        "Left Shift", "Right Shift", "Left Ctrl", "Right Ctrl", "Left Alt", "Right Alt", "", "", "", "", "", "", "", "", "", "",
        "", "", "", "", "", "", "", "", "", "", ";", "=", ",", "-", ".", "/",
        "`", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "",
        "", "", "", "", "", "", "", "", "", "", "", "[", "\\", "]", "'", "",
        "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "",
        "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", ""
    };
    return kKeyNames[keycode];
}

inline bool IsGameWindowFocused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

// ============================================================================
// 6. Echo-Deduplicated Dual-Edge Hotkey Tracker
// ============================================================================
// Combines ReShade's event-driven key state (works even when overlay is open with
// InputProcessing=2 and catches sub-frame <4ms taps) with physical GetAsyncKeyState(vk)&0x8000
// during focused gameplay (immune to UE4 Game-Thread stutter / PeekMessageW coalescing /
// ReShade is_key_repeated() false positives), with strict echo suppression (zero double-toggles),
// zero phantom key-UP toggles on key/preset switches, and zero Win32 hooks.
struct HotkeyEdgeTracker {
    int     last_vk = 0;
    bool    was_down = false;
    bool    hw_was_down = false;
    bool    suppress_next_rs_echo = false;
    int64_t suppress_echo_until_ms = 0;
    int64_t last_hw_down_ms = 0;

    static int64_t SteadyNowMs() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static bool QueryPhysicalKeyDown(int vk) noexcept {
        if (vk <= 0 || vk >= 256) return false;
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

    void Reset() noexcept {
        last_vk = 0;
        was_down = false;
        hw_was_down = false;
        suppress_next_rs_echo = false;
        suppress_echo_until_ms = 0;
        last_hw_down_ms = 0;
    }

    bool PollRaw(int vk, bool rs_down, bool rs_pressed, bool rs_released,
                 bool hw_valid, bool hw_down, bool suppress_input, int64_t now_ms) noexcept {
        if (vk <= 0 || vk >= 256) {
            Reset();
            return false;
        }
        if (last_vk != vk) {
            last_vk = vk;
            was_down = rs_down;
            hw_was_down = hw_valid ? hw_down : false;
            suppress_next_rs_echo = false;
            suppress_echo_until_ms = 0;
            last_hw_down_ms = (hw_valid && hw_down) ? now_ms : 0;
            return false;
        }

        const bool hw_edge = hw_valid && hw_down && !hw_was_down && !was_down;
        const bool rs_press_edge = rs_pressed || (rs_down && !was_down);
        const bool rs_release_only_edge = !rs_press_edge && rs_released && !was_down;
        const bool rs_edge = rs_press_edge || rs_release_only_edge;

        // Never allow ReShade echo suppression to expire while the key is still physically held down
        // (fixes 80-150ms human taps double-toggling back off on WM_KEYUP when WM_KEYDOWN was delayed/missed).
        if (hw_valid && hw_down) {
            last_hw_down_ms = now_ms;
            if (suppress_next_rs_echo)
                suppress_echo_until_ms = now_ms + 250;
        }

        if (suppress_input) {
            was_down = rs_down;
            hw_was_down = hw_valid ? hw_down : false;
            suppress_next_rs_echo = false;
            suppress_echo_until_ms = 0;
            if (rs_released && !(hw_valid && hw_down))
                last_hw_down_ms = 0;
            return false;
        }

        bool triggered = false;
        if (hw_edge) {
            triggered = true;
            if (!rs_down && !rs_pressed && !rs_released) {
                suppress_next_rs_echo = true;
                suppress_echo_until_ms = now_ms + 250;
            } else {
                suppress_next_rs_echo = false;
            }
        } else if (rs_edge) {
            const bool recent_hw_release =
                hw_valid && rs_release_only_edge &&
                (hw_was_down ||
                 (last_hw_down_ms > 0 && now_ms >= last_hw_down_ms && (now_ms - last_hw_down_ms) <= 250));
            if (suppress_next_rs_echo && now_ms <= suppress_echo_until_ms) {
                suppress_next_rs_echo = false;
            } else if (hw_valid && hw_was_down && hw_down) {
                suppress_next_rs_echo = false;
            } else if (recent_hw_release) {
                suppress_next_rs_echo = false;
            } else {
                triggered = true;
                suppress_next_rs_echo = false;
            }
        }

        if (suppress_next_rs_echo && !(hw_valid && hw_down) && now_ms > suppress_echo_until_ms)
            suppress_next_rs_echo = false;
        if (rs_released && !(hw_valid && hw_down))
            last_hw_down_ms = 0;

        was_down = rs_down;
        hw_was_down = hw_valid ? hw_down : false;
        return triggered;
    }

    bool Poll(reshade::api::effect_runtime *runtime, int vk,
              bool overlay_open = false, bool suppress_input = false) noexcept {
        if (!runtime || vk <= 0 || vk >= 256) {
            Reset();
            return false;
        }
        const uint32_t uvk = static_cast<uint32_t>(vk);
        const bool focused = IsGameWindowFocused();
        const bool rs_down = runtime->is_key_down(uvk);
        const bool rs_pressed = runtime->is_key_pressed(uvk);
        const bool rs_released = runtime->is_key_released(uvk);
        if (!focused && vk == VK_SNAPSHOT)
            return PollRaw(vk, rs_down, rs_pressed, rs_released, false, false, true, SteadyNowMs());
        const bool hw_valid = focused && !overlay_open;
        const bool hw_down = hw_valid ? QueryPhysicalKeyDown(vk) : false;
        return PollRaw(vk, rs_down, rs_pressed, rs_released,
                       hw_valid, hw_down, suppress_input, SteadyNowMs());
    }

    void Sync(reshade::api::effect_runtime *runtime, int vk, bool overlay_open = false) noexcept {
        if (!runtime || vk <= 0 || vk >= 256) {
            Reset();
            return;
        }
        const uint32_t uvk = static_cast<uint32_t>(vk);
        const bool hw_valid = IsGameWindowFocused() && !overlay_open;
        last_vk = vk;
        was_down = runtime->is_key_down(uvk);
        hw_was_down = hw_valid ? QueryPhysicalKeyDown(vk) : false;
        suppress_next_rs_echo = false;
        suppress_echo_until_ms = 0;
        last_hw_down_ms = (hw_valid && hw_was_down) ? SteadyNowMs() : 0;
    }
};

} // namespace fo32_runtime
