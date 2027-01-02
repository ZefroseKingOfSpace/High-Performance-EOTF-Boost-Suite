// ============================================================================
// WuWa_GlareBloom.addon64 / WuWa_GlareBloom_EOTF.addon64
// Native DirectX 12 ReShade 6.x Add-on for Wuthering Waves:
//   Stage 1 (Pre-Tonemap, no extra passes):
//     In-place UE4 BloomCombinePS Stiles-Holladay / CIE eye-glare upgrade
//   Stage 2 (Post-Tonemap / Pre-UI FP16, optional - default Off):
//     5-Mip HDR Ocular Glare Compute Pyramid (1/2 .. 1/32)
//   Stage 3 (WUWA_INCLUDE_EOTF=1, Post-UI / Pre-FG R10G10B10A2 3840x2160):
//     FO32U2P (Firmware F06) HDR Brightness Boost + Highlight Contrast +
//     Clean Screenshot Capture Ring running 1x per native frame before DLSS-FG
//
// Build targets:
//   /DWUWA_INCLUDE_EOTF=0 -> WuWa_GlareBloom.addon64 (zero EOTF compiled in)
//   /DWUWA_INCLUDE_EOTF=1 -> WuWa_GlareBloom_EOTF.addon64 (shared CmdTrack)
// ============================================================================

#ifndef WUWA_INCLUDE_EOTF
#define WUWA_INCLUDE_EOTF 0
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#pragma comment(lib, "user32.lib")

#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
#define IMGUI_DISABLE_OBSOLETE_FUNCTIONS
#endif
#ifndef ImTextureID
#define ImTextureID ImU64
#endif
#include <imgui.h>
#include <reshade.hpp>

#include "bloom_combine_dxil.hpp"
#include "wuwa_glare_dxil.hpp"
#include "fo32u2p_eotf_runtime.hpp"
#include "fo32u2p_prefg_engine.hpp"
#include "fo32u2p_ui_i18n.hpp"
#if WUWA_INCLUDE_EOTF
#include "fo32u2p_eotf_dxil.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace reshade::api;
using fo32_i18n::Tr;

#if WUWA_INCLUDE_EOTF
extern "C" __declspec(dllexport) const char *NAME = "WuWa Ocular Glare Bloom + FO32U2P EOTF";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "DX12 WuWa Eye-Glare, Extra HDR Glow, and Pre-Frame-Gen FO32U2P (F06) HDR Brightness Boost.";
#else
extern "C" __declspec(dllexport) const char *NAME = "WuWa Ocular Glare Bloom";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Native DX12 WuWa Eye-Glare Patch and Optional 5-Mip HDR Glow with RenoDX Sync.";
#endif

namespace wuwa_glare_internal {

constexpr const char *kConfigSection = "WuWa_GlareBloom";
#if WUWA_INCLUDE_EOTF
constexpr const char *kEotfConfigSection = "FO32U2P_EOTF_PreFG";
constexpr const char *kOverlayTitle      = "Glare Bloom + EOTF";
#else
constexpr const char *kOverlayTitle      = "Glare Bloom";
#endif

constexpr const char *kPresetSections[3] = {
    "renodx-preset1",
    "renodx-preset2",
    "renodx-preset3"
};

constexpr int      kBloomMips = 5; // 1/2 .. 1/32
constexpr int      kPresentFallbackDebounceFrames = 6; // Skips DLSS FG (2x) / Blackwell MFG (3x/4x) generated frames
constexpr uint32_t kMaxTrackedRTVs = 8;
constexpr uint32_t kMaxTrackedTableSlots = 64;
constexpr uint32_t kMaxTrackedConstEntries = 8;
constexpr uint32_t kMaxTrackedConstDwords = 64; // Sized for full D3D12 root signature constant range
constexpr uint32_t kMaxTrackedRootDescs = 16;
constexpr uint32_t kWuWaBloomCombineHashLive   = 0xA46C7647u; // Current WuWa BloomCombinePS (cb0[52/59/66/73/74])
constexpr uint32_t kWuWaBloomCombineHashLegacy = 0x49CAEB7Bu; // Legacy 3.4/3.5 BloomCombinePS fallback (cb0[51/58/65/72/73], zero runtime cost)

// Verified Wuthering Waves LGUI UI / Menu / Text / Status / Map / Video pixel shader CRC32 hashes
// (26 current 1-RT DX12 hashes + 15 legacy 3.4/3.5 fallback hashes + 26 RenoDX DXIL replacement hashes).
// Excludes 7-MRT G-Buffer shaders; legacy entries have zero per-frame cost (checked once at OnInitPipeline).
constexpr uint32_t kWuWaUIShaderHashes[] = {
    // Current WuWa GBRT RenoDX LGUI UI / Menu / Text / Status / Map hashes
    0x9DF71C53u, 0xBFC63B9Cu, 0xC1B1BADEu, 0x10D94CFFu, 0xB3327C57u,
    0x1C8C1E28u, 0x4D0ABA74u, 0x65BAC21Au, 0xF252B569u, 0x85E6992Fu,
    0x251EC412u, 0x49021225u, 0x8F1EA393u, 0x1A10C2DBu, 0xB29A616Cu,
    0x95E83965u, 0xB3AAC094u, 0xF16240DAu, 0xD8C1505Fu,
    0xFA3E8559u, 0xFA7ED3CCu, 0x4D28DB5Du, 0x84139AA0u, 0x23F53820u,
    0x2A48E6CCu, 0x5A28BA02u,
    // Legacy 3.5 / 3.4 UI & Video fallback hashes
    0x9D8F9163u, 0x8DAC982Au, 0x92A0A9ACu, 0x2C3E9989u, 0x51E854CFu,
    0x9B7C5123u, 0x3EE7FE93u, 0x43483FD7u,
    0x10A5FBBAu, 0xD18D8A41u, 0x69F7CB0Du, 0xC998F274u, 0x798ACE19u,
    0xF31E31F7u, 0xDBEC487Cu,
    // RenoDX GBRT replacement UI DXIL hashes
    0x00C58D50u, 0x055FFD19u, 0x1285AB59u, 0x18C159B0u, 0x1B7F6746u,
    0x27F5F6DEu, 0x2CA3A887u, 0x2DE6D47Du, 0x305C3BBBu, 0x4084482Bu,
    0x4EB135BAu, 0x584487A4u, 0x5B1838D5u, 0x5D3AE5C4u, 0x6ADE37EFu,
    0x715B9D86u, 0x737E1860u, 0x97F0406Fu, 0xA86C8957u, 0xB7E0CDECu,
    0xC863F731u, 0xCE5E677Cu, 0xE958F66Fu, 0xF89000D4u, 0xF90CA3CCu,
    0xFC8021A9u,
    // WuWa 4.0 LGUI UI game hashes (verified from RenoDX v0.2026.1223.0832 + v0.2026.1225.0438)
    0x11632A82u, 0x16A0F01Du, 0x17937FB1u, 0x314431BDu, 0x31B79E7Eu,
    0x3C1DCA87u, 0x3E9B9F3Du, 0x50FC9A1Du, 0x5E27090Bu, 0x85898E9Eu,
    0x85B3B15Cu, 0x9C7B6454u, 0xA6AA0958u, 0xA731F330u, 0xAD63BBD9u,
    0xB44B2B93u, 0xB4B37435u, 0xB82D584Fu, 0xBB764C0Bu, 0xBD8598D2u,
    0xCE0A4F20u, 0xF32E7F82u, 0xFF9DCA89u,
    // WuWa 4.0 LGUI UI RenoDX DXIL replacement hashes
    0x74F41BD8u, 0x9C6A1624u, 0x27D90CEEu, 0x857709A9u, 0x0A9DFB9Au,
    0x83627906u, 0x56285F1Du, 0x89583489u, 0x433FEAA6u, 0xA7A59121u,
    0xE356A19Eu, 0xC22C4932u, 0xB41B694Bu, 0x24A326C5u, 0x0CC25584u,
    0x838C9CACu, 0x6BBA6EBDu, 0x81E91570u, 0xB0E8CCA4u, 0xEE6CA66Bu,
    0x41842666u, 0x3BA09B32u, 0x459D1824u
};

// Verified 1-RT DX12 Output / Tonemapper pixel shader CRC32 hashes (zero runtime cost at OnInitPipeline).
constexpr uint32_t kWuWaOutputShaderHashes[] = {
    // 3.4 / 3.5 Output & Tonemapper fallback hashes
    0x152F9C49u, 0x17F3919Bu, 0x26EBFEECu, 0x2A860B0Fu, 0x3300EA97u,
    0x3514C8E5u, 0x48AE954Bu, 0x4EF0A3BBu, 0x7591FD94u, 0x78E96492u,
    0x972473D4u, 0xA8277D9Cu, 0xAB68A073u, 0xBA55D64Du, 0xDFC0F998u,
    0xE97D41C7u, 0xF8B26AE0u, 0x1E413351u, 0x6691F295u, 0x825AFCC9u,
    0x8FCFEF14u, 0xCB3EFD82u, 0xDCDE30DEu, 0xABEC133Cu, 0x71C6EE59u,
    0x581ECAA5u, 0x4EB6E00Eu, 0x7EFBF817u, 0x91ED54E1u, 0xD2E356A6u,
    0xED7679CAu,
    // Current GBRT RenoDX Output & Tonemapper shaders
    0x5B5687D5u, 0x5E54FB0Bu, 0x79E3A78Au, 0x7D6141D6u, 0xA41B8637u,
    0xED0BAE77u, 0xF3173511u, 0xDC0AA668u, 0xED9E3DE1u, 0x13E41BD6u,
    0x3D43ABDAu, 0x4AE2284Bu, 0x56D7B418u, 0x573060A3u, 0x5C4FF5B3u,
    0x5E4A3879u, 0x6A032570u, 0x844A0F97u, 0x8D0FD493u, 0xDCFD2686u,
    0xE5CAB17Du, 0x4BA51CDAu, 0x767A7636u, 0xD57F43E3u, 0xF5D10B2Eu,
    0x07D1F17Au, 0x2233AF2Eu, 0x4155E884u, 0x5142F288u, 0x61E1E4A3u,
    0x75973802u, 0x7EBDB983u, 0x87D96707u, 0x91F5048Au, 0x97FD5850u,
    0xA4B7CE7Au, 0xBD7A2D3Bu, 0xC119E749u, 0xCBF934A8u, 0xD85B3BDAu,
    0xEE4A50ADu, 0xF708B2AEu, 0x00A875FDu, 0x326F4BCDu, 0x33DE963Au,
    0x4125F9FBu, 0x759953B9u, 0x78BBF26Cu, 0x85BE1B49u, 0xABC4115Eu,
    0x0D924ABEu, 0x3A69BD62u, 0x432C86D1u, 0x55CFAE4Eu, 0x5F0A7378u,
    0x5FB03709u, 0x60E4BC31u, 0x64C7CB8Du, 0x76F500C0u, 0x792C10C2u,
    0x798B4CC4u, 0x7B3B3D45u, 0x8B9DF5DEu, 0x92A874EDu, 0x9B50815Fu,
    0x9E15FA8Bu, 0x9F337E4Du, 0xA2FFAED7u, 0xC6355784u, 0xC6AD4BB2u,
    0xD0BD4973u, 0xD2217A4Du, 0xD2562CF6u, 0xD9B44C22u, 0xE150EC58u,
    0xEC4DC14Du, 0xF4B812CBu,
    // RenoDX GBRT replacement Output / Tonemapper DXIL hashes
    0x0309F96Eu, 0x03A054C9u, 0x03F2F822u, 0x0409A7CBu, 0x06898D90u,
    0x108758AEu, 0x11275779u, 0x132C6B11u, 0x19B530BAu, 0x1A51FAF4u,
    0x1D9469EAu, 0x1DD62F38u, 0x2066FF39u, 0x222AC0B8u, 0x23215AD9u,
    0x25E5BF81u, 0x269D070Cu, 0x2B9D2886u, 0x2F21F11Fu, 0x2F5A265Fu,
    0x310B56CCu, 0x34594332u, 0x4029987Fu, 0x420FA454u, 0x42651444u,
    0x42B2FB52u, 0x4353FEA0u, 0x47EA31F8u, 0x49E005F9u, 0x4BE44F16u,
    0x4BED2E6Du, 0x4C023DA8u, 0x4C84E8DDu, 0x4CA217D7u, 0x4E5C02F2u,
    0x500E2D23u, 0x52C052A6u, 0x58DF6736u, 0x5D97F8AAu, 0x6084A43Fu,
    0x679E50C7u, 0x6A4AA375u, 0x6E465AF6u, 0x717C3420u, 0x71DE1E15u,
    0x75378837u, 0x78F4A086u, 0x7954B385u, 0x7A132A53u, 0x7C99E5D2u,
    0x80202782u, 0x82DED8A3u, 0x84A0CAA8u, 0x84CED59Au, 0x86A7A8A8u,
    0x88B4D4FBu, 0x8A21A544u, 0x8CC0F635u, 0x8ED90F89u, 0x8F5868BFu,
    0x92ED9CA1u, 0x96319C6Du, 0x9A43F48Fu, 0x9D053F86u, 0xA02D51D3u,
    0xA6F936B5u, 0xA75DED17u, 0xAA9A5592u, 0xB013CBB8u, 0xB0451994u,
    0xB0509C0Bu, 0xB3BA27F2u, 0xB6E9B495u, 0xB943886Bu, 0xBAC4979Du,
    0xBCFA944Eu, 0xBDAB6F6Du, 0xBDE2487Fu, 0xCA558C18u, 0xCCFACCD8u,
    0xD273F0B4u, 0xD31F06D2u, 0xD431B480u, 0xD643EE7Eu, 0xD64BA38Du,
    0xD73C0D91u, 0xDA7092E8u, 0xDC2BFDD2u, 0xDE8FEDC6u, 0xDFEE3548u,
    0xE0F17EC2u, 0xEA9ADE9Cu, 0xED5F27B9u, 0xF2B25254u, 0xF342EC7Eu,
    0xF5160936u, 0xFA88358Cu, 0xFB305EEEu, 0xFBA3CA5Eu, 0xFC148AEDu,
    0xFC3BF3EBu,
    // RenoDX 18:05 (build_utc=2026-12-14T00:15:38Z) recompiled 1-RT Output / Tonemapper DXIL hashes
    0x3F731DA0u, 0x729D1173u, 0x9B56E508u, 0xD2403809u,
    // WuWa 4.0 3D-LUT Output / Tonemapper game hashes (verified from RenoDX v0.2026.1223.0832 + v0.2026.1225.0438)
    0x08C0F972u, 0x0A216F83u, 0x1D060CDFu, 0x20CF480Bu, 0x22ABEC90u,
    0x249CB02Eu, 0x261F8D6Du, 0x267C84A9u, 0x47C059A5u, 0x4A1D989Bu,
    0x4B770926u, 0x4F716DD6u, 0x58F43D44u, 0x5BD69131u, 0x6DBCB59Bu,
    0x707CA6A7u, 0x7299B017u, 0x74BA273Fu, 0x80D496ACu, 0x87216239u,
    0x8D567E3Bu, 0x8F0FA799u, 0x961E2D13u, 0xA0676A95u, 0xA2648524u,
    0xAB0398B3u, 0xC03CFEE8u, 0xC2DEF71Bu, 0xD408AF31u, 0xDB37C193u,
    0xE044EB32u, 0xE1E4E40Bu, 0xEED0FE85u, 0xF03F46D8u,
    // WuWa 4.0 3D-LUT Output / Tonemapper RenoDX DXIL replacement hashes
    0x8CAFFC3Bu, 0x0CF30FE5u, 0x1BCBA2B9u, 0xC82775A0u, 0x8906CA76u,
    0x08EA6013u, 0xBF0CBCF3u, 0xB1B072A9u, 0xDF6EE9ACu, 0xEB340831u,
    0x7EC666C0u, 0x6F806A99u, 0x14888FAEu, 0xC21F5285u, 0x946C103Cu,
    0x4EB5AF77u, 0xD5D06921u, 0x515D0902u, 0xE7B51475u, 0xE512A8EDu,
    0x2F7C86CCu, 0x8B0C7F3Au, 0x2915AA2Cu, 0x0A4AC5E4u, 0xA2C2BB3Du,
    0xEA63CBD6u, 0xF9580F0Bu, 0xFA04B07Du, 0x160B7BDDu, 0x3EA6F1A5u,
    0x64895AFFu, 0x72ECD8FEu, 0x3F4C919Bu, 0x88C5BA46u,
    // WuWa 4.0+ RenoDX (2026-12-31) recompiled 1-RT Output / Tonemapper DXIL hashes
    0x00793006u, 0x03BEA08Bu, 0x099E6948u, 0x0A2DE98Du, 0x0A609543u,
    0x0C3CEE08u, 0x0D7D72A0u, 0x0E771AB9u, 0x11F8368Du, 0x163726DCu,
    0x17E6C607u, 0x1A107B4Fu, 0x208BCEFDu, 0x231B9755u, 0x237BC376u,
    0x23DBCEEFu, 0x243CC446u, 0x2591D967u, 0x28F91595u, 0x29604DC7u,
    0x2E717D3Au, 0x32AB623Bu, 0x3428F138u, 0x361E89A6u, 0x38149AADu,
    0x3AC4630Fu, 0x41DA4D16u, 0x5435A2A8u, 0x556B791Bu, 0x579550D9u,
    0x5E3FF859u, 0x5E6DBE9Eu, 0x61291470u, 0x613BB45Au, 0x613F60FEu,
    0x615C0DCDu, 0x6203D0D6u, 0x62207057u, 0x623CDBD9u, 0x6361D5CAu,
    0x644A36DCu, 0x6525A86Fu, 0x6634E9B4u, 0x668D054Cu, 0x690897FAu,
    0x6D68386Fu, 0x6E9BB8E7u, 0x73911C2Fu, 0x75791794u, 0x76A2608Cu,
    0x79EA2FC5u, 0x7E0B8316u, 0x7F8FB514u, 0x804E00A0u, 0x83E6867Du,
    0x842E4730u, 0x84BA93F7u, 0x859E1F8Cu, 0x85F97C22u, 0x8BB2986Cu,
    0x8F1FB1A5u, 0x9210F2A9u, 0x9666BE4Cu, 0x9810256Bu, 0x99481BAEu,
    0x99F5353Bu, 0x9B628DCCu, 0x9D21AC35u, 0x9E5E8A09u, 0xA214B9B7u,
    0xA33E7E91u, 0xA4085A85u, 0xA4B28D49u, 0xA70B2400u, 0xA72655CAu,
    0xAEEF7CC8u, 0xAF3C199Fu, 0xB6352555u, 0xB6533CC2u, 0xB76B35D9u,
    0xB8144204u, 0xB918A9B5u, 0xBA0531B3u, 0xBB6FE995u, 0xBC70451Cu,
    0xBE44FF01u, 0xBE9E9281u, 0xC549653Bu, 0xC730664Bu, 0xCDD4EAFCu,
    0xCE335953u, 0xD217A9B7u, 0xD2AC7BF8u, 0xD3097B4Bu, 0xD37EF7CAu,
    0xD4729B06u, 0xDAF1D27Cu, 0xE0AC8C31u, 0xE2EDF17Au, 0xE7FDE8FDu,
    0xEAE2B85Eu, 0xEDD8164Eu, 0xEEA88A0Eu, 0xF32D8613u, 0xF681ACB5u,
    0xFE4BD2EEu
};

uint32_t ComputeCRC32(const uint8_t *data, size_t size) {
    static constexpr uint32_t kTable[256] = {
        0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu, 0xE963A535u, 0x9E6495A3u,
        0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u, 0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u,
        0x1DB71064u, 0x6AB020F2u, 0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
        0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u, 0xFA0F3D63u, 0x8D080DF5u,
        0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u, 0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu,
        0x35B5A8FAu, 0x42B2986Cu, 0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
        0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u, 0xCFBA9599u, 0xB8BDA50Fu,
        0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u, 0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du,
        0x76DC4190u, 0x01DB7106u, 0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
        0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du, 0x91646C97u, 0xE6635C01u,
        0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu, 0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u,
        0x65B0D9C6u, 0x12B7E950u, 0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
        0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u, 0xA4D1C46Du, 0xD3D6F4FBu,
        0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u, 0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u,
        0x5005713Cu, 0x270241AAu, 0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
        0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u, 0xB7BD5C3Bu, 0xC0BA6CADu,
        0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au, 0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u,
        0xE3630B12u, 0x94643B84u, 0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
        0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu, 0x196C3671u, 0x6E6B06E7u,
        0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu, 0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u,
        0xD6D6A3E8u, 0xA1D1937Eu, 0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
        0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u, 0x316E8EEFu, 0x4669BE79u,
        0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u, 0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu,
        0xC5BA3BBEu, 0xB2BD0B28u, 0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
        0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu, 0x72076785u, 0x05005713u,
        0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u, 0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u,
        0x86D3D2D4u, 0xF1D4E242u, 0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
        0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u, 0x616BFFD3u, 0x166CCF45u,
        0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u, 0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu,
        0xAED16A4Au, 0xD9D65ADCu, 0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
        0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u, 0x54DE5729u, 0x23D967BFu,
        0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u, 0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du
    };
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i)
        crc = (crc >> 8) ^ kTable[(crc ^ data[i]) & 0xFFu];
    return ~crc;
}

bool IsKnownWuWaUIHash(uint32_t h) {
    for (uint32_t k : kWuWaUIShaderHashes) {
        if (k == h) return true;
    }
    return false;
}

bool IsKnownWuWaOutputHash(uint32_t h) {
    for (uint32_t k : kWuWaOutputShaderHashes) {
        if (k == h) return true;
    }
    return false;
}

#if WUWA_INCLUDE_EOTF
// Verified Wuthering Waves MediaPlayer video-decode pixel shader CRC32 hashes
// (2 native UE4 DXIL hashes + 2 RenoDX VideoPost replacement DXIL hashes; zero per-frame cost at OnInitPipeline).
constexpr uint32_t kWuWaVideoShaderHashes[] = {
    0x2065A2FCu, 0x44AEF13Du, // Native UE4 MediaPlayer video decode PS
    0x2E4C7D63u, 0x6288518Cu  // RenoDX VideoPost replacement DXIL
};

bool IsKnownWuWaVideoHash(uint32_t h) {
    for (uint32_t k : kWuWaVideoShaderHashes) {
        if (k == h) return true;
    }
    return false;
}
#endif

// ============================================================================
// Settings & Live Sync Structs
// ============================================================================

struct AddonSettings {
    // Stage 1: Built-in UE4 BloomCombinePS Patch (no extra render passes)
    int   native_ue4_glare_step = 4;      // 0 = Off, 1 = 25%, 2 = 50%, 3 = 75%, 4 = 100%
    float native_bloom_intensity = 100.0f; // 0%..200% direct hardware OMSetBlendFactor scale when RenoDX does not own bloom

    // Stage 2: Optional 5-Mip Extra HDR Glow Overlay (defaults Off -> 0 VRAM allocated)
    bool  enable_bloom = false;
    bool  strict_3d_only = true;

    // RenoDX Sync
    bool  sync_renodx = true;
    bool  auto_scale_from_paper_white = true;
    int   preset_mode = 0; // 0 = Auto, 1..3 = Preset #1..#3

    // Manual fallback / baseline brightness values (never overwritten by RenoDX auto-sync)
    float peak_nits = fo32_runtime::kMonitorDefaultRollOffNits; // 1000 nits
    float paper_white_nits = 203.0f;
    float ui_nits = 203.0f;
    int   pre_ui_gamma = 1; // 0 = sRGB, 1 = Gamma 2.2, 2 = Gamma 2.4
    float bloom_threshold_nits = 173.0f; // Manual cutoff (preserved across Auto-Scale toggles)

    float peak_shoulder_start = 0.92f;
    float bloom_intensity = 0.30f;
    float glare_blend = 0.60f;
    float ocular_psf_curve = 0.75f;
    float soft_knee = 0.50f;
    float glare_scatter_radius = 1.25f;
    float bloom_saturation = 1.00f;
    float firefly_suppression = 0.65f;
    float vfx_emissive_bleed = 0.15f;

    int   hotkey_bloom = 0;
};

constexpr AddonSettings kDefaults{};

using fo32_runtime::AtomicUpdateIniSections;
using fo32_runtime::CheckD3D12TypedUavLoadSupport;
using fo32_runtime::EnsureCollisionSafePresetBackup;
using fo32_runtime::FormatBoolIni;
using fo32_runtime::FormatFloatIni;
using fo32_runtime::FormatIntIni;
using fo32_runtime::GetPresetPathString;
using fo32_runtime::HasPresetPathChanged;
using fo32_runtime::IniSectionBlock;
using fo32_runtime::IsSwapchainHdrFormat;
using fo32_runtime::NormalizeColorViewFormat;
using fo32_runtime::ParseIniBool;
using fo32_runtime::ParseIniFloat;
using fo32_runtime::ParseIniInt;
using fo32_runtime::ReadIniSectionFromFile;
using fo32_runtime::TrimCopy;
using fo32_runtime::Utf8ToPath;

using fo32_prefg::D3D12HeapSnapshot;
using fo32_prefg::EmitSafeBarrier;
using fo32_prefg::EmitSafeBarrierPair;
using fo32_prefg::EmitSafeBarriers;
using fo32_prefg::IsD3D12DirectCommandList;
using fo32_prefg::RestoreD3D12DescriptorHeaps;
using fo32_prefg::SnapshotD3D12DescriptorHeaps;

#if WUWA_INCLUDE_EOTF
using fo32_runtime::ApplyEotfKeyValue;
using fo32_runtime::BuildEotfAddonCB;
using fo32_runtime::ComputeEotfNeed;
using fo32_runtime::DetectSwapchainInputMode;
using fo32_runtime::EotfAddonCB;
using fo32_runtime::EotfConfig;

constexpr EotfConfig kEotfDefaults{};
#endif // WUWA_INCLUDE_EOTF

struct PresetSnapshot {
    bool  valid = false;
    bool  has_peak = false;
    bool  has_paper_white = false;
    bool  has_ui_nits = false;
    bool  has_swapchain_gamma = false;
    bool  has_scene_gamma = false;
    bool  has_bloom = false;
    float peak = fo32_runtime::kMonitorDefaultRollOffNits;
    float paper_white = 203.0f;
    float ui_nits = 203.0f;
    int   swapchain_gamma = 1;
    int   scene_gamma = 1;
    float bloom = 100.0f;
    uint32_t extra_sig = 0; // Tracks other RenoDX slider changes so Auto preset switch notices edits
};

struct alignas(16) GlareCB {
    float    PeakNits;
    float    PaperWhiteNits;
    float    BloomThresholdNits;
    float    SoftKnee;

    float    BloomIntensity;
    float    GlareBlend;
    float    GlareScatterRadius;
    float    BloomSaturation;

    float    UINits;
    int32_t  SwapChainGamma;
    float    PeakShoulderStart;
    int32_t  ColorSpaceMode;

    uint32_t SrcWidth;
    uint32_t SrcHeight;
    uint32_t DstWidth;
    uint32_t DstHeight;

    float    FireflySuppression;
    float    VFXEmissiveBleed;
    float    OcularPSFCurve;
    int32_t  UpsampleLevel;

    uint32_t BaseWidth;
    float    UpsampleHiWeight;
    float    UpsampleUpWeight;
    float    ExtractSkipRawThresh;
};

static_assert(sizeof(GlareCB) == 96, "GlareCB must stay 96 bytes (24 DWORDs)");
static_assert((sizeof(GlareCB) % 16) == 0, "GlareCB must be 16-byte aligned");
static_assert((sizeof(GlareCB) / sizeof(uint32_t)) + 3 <= 64, "DX12 root signature 64-DWORD budget");

struct Tex2D {
    resource       res{ 0 };
    resource_view  srv{ 0 };
    resource_view  uav{ 0 };
    uint32_t       width = 0;
    uint32_t       height = 0;
    format         fmt = format::unknown;
    resource_usage state = resource_usage::undefined;
    bool           valid() const { return res.handle != 0; }
};

struct IoTexPair {
    uint32_t width = 0;
    uint32_t height = 0;
    format   fmt = format::unknown;
    Tex2D    src;
    Tex2D    out;
};

#if WUWA_INCLUDE_EOTF
struct EotfStageGpu {
    pipeline_layout layout{ 0 };
    pipeline        pipe{ 0 };
};

struct EotfIoRing {
    Tex2D    src[2];
    Tex2D    out_boost;
    Tex2D    shot_backup; // Lazy deferred-screenshot backup (Present-thread only; isolated from render-thread out_boost)
    Tex2D    inv_src;     // Lazy inverse-strip source matching swapchain bb_norm (Present-thread only)
    Tex2D    inv_out;     // Lazy inverse-strip output matching swapchain bb_norm (Present-thread only)
    uint32_t width = 0;
    uint32_t height = 0;
    format   fmt = format::unknown;

    int      last_captured_slot = -1;
    int      next_capture_slot = 0;
    uint64_t slot_fence_token[2] = { 0, 0 };
    uint64_t slot_fence_val[2] = { 0, 0 };
    bool     slot_needs_post_signal[2] = { false, false };
    uint64_t slot_reader_token[2] = { 0, 0 };
    uint64_t slot_reader_val[2] = { 0, 0 };
    bool     slot_valid[2] = { false, false };
};
#endif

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

struct GpuState {
    // Shared swapchain metadata & D3D12 zero-copy view caches (used by both Stage 2 Glare and Stage 3 EOTF)
    device               *dev = nullptr;
    std::atomic<uint32_t> bb_width{ 0 };
    std::atomic<uint32_t> bb_height{ 0 };
    std::atomic<uint32_t> bb_format{ 0 };
    std::atomic<int>      bb_color_space{ static_cast<int>(color_space::unknown) };
    std::atomic<int>      dxgi_output_cs_fallback{ static_cast<int>(color_space::unknown) };
    std::atomic<bool>     bb_is_hdr{ true };
    std::atomic<bool>     bb_supports_srv{ false };
    std::atomic<bool>     bb_supports_uav{ false };
    std::atomic<uint32_t> bb_handle_count{ 0 };
    std::array<std::atomic<uint64_t>, 16> bb_handles{};
    int64_t               last_dxgi_output_probe_ms = 0;
    bool                  d3d12_typed_uav_load = false;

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

    // Per-queue synchronization fences keyed by ID3D12CommandQueue* (prevents cross-queue fence aliasing)
    std::unordered_map<uint64_t, QueueFenceState> queue_fences;
    uint64_t next_queue_token          = 1;
    int      presents_since_retire_eof = 0;
    std::array<std::atomic<uint64_t>, 16> known_exec_queue_keys{};
    std::vector<RetiredGpuObject> retired_queue;
    std::chrono::steady_clock::time_point glare_idle_since{};
    bool glare_idle_timer_armed = false;
#if WUWA_INCLUDE_EOTF
    std::chrono::steady_clock::time_point eotf_idle_since{};
    bool eotf_idle_timer_armed = false;
#endif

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

    // Stage 2: 5-Mip Glare GPU state
    bool initialized = false;
    bool init_failed = false;
    std::string status_msg = "Standby (Off by default)";

    pipeline_layout layout{ 0 };
    sampler         linear_sampler{ 0 };
    pipeline        cs_bloom_extract{ 0 };
    pipeline        cs_bloom_extract_pq{ 0 };
    pipeline        cs_bloom_extract_scrgb{ 0 };
    pipeline        cs_bloom_down{ 0 };
    pipeline        cs_bloom_up{ 0 };
    pipeline        cs_composite{ 0 };
    pipeline        cs_composite_pq{ 0 };
    pipeline        cs_composite_scrgb{ 0 };
    pipeline        cs_composite_inplace{ 0 };
    pipeline        cs_composite_inplace_pq{ 0 };
    pipeline        cs_composite_inplace_scrgb{ 0 };

    uint32_t  mip_width = 0;
    uint32_t  mip_height = 0;
    IoTexPair io_cache[2];
    Tex2D     bloom_down[kBloomMips];
    Tex2D     bloom_up[kBloomMips - 1];

#if WUWA_INCLUDE_EOTF
    // Stage 3: Pre-FG FO32U2P (F06) EOTF GPU state
    static constexpr uint32_t kTsSlots = 8;

    bool         eotf_initialized = false;
    bool         eotf_init_failed = false;
    EotfStageGpu st_setup;
    EotfStageGpu st_build;
    EotfStageGpu st_solve;
    EotfStageGpu st_hl_h;
    EotfStageGpu st_hl_v;
    EotfStageGpu st_main;
    EotfStageGpu st_main_inplace;
    EotfStageGpu st_inv_shot;
    EotfStageGpu st_hud_apl;

    // Optional D3D12 SM6.0 specialized EOTF pipelines sharing st_hl_h / st_main / st_main_inplace layouts
    pipeline     pipe_hl_h_pq{ 0 };
    pipeline     pipe_hl_h_scrgb{ 0 };
    pipeline     pipe_main_pq_clean{ 0 };
    pipeline     pipe_main_scrgb_clean{ 0 };
    pipeline     pipe_main_ip_pq_fast{ 0 };
    pipeline     pipe_main_ip_pq_full{ 0 };
    pipeline     pipe_main_ip_scrgb_fast{ 0 };
    pipeline     pipe_main_ip_scrgb_full{ 0 };

    sampler      smp_point{ 0 };
    sampler      smp_linear{ 0 };

    // Optional D3D12 hardware timestamp telemetry (non-blocking ring, per-queue fenced)
    query_heap   ts_heap{ 0 };
    resource     ts_readback{ 0 };
    uint64_t     ts_fence_token[kTsSlots]{};
    uint64_t     ts_fence_val[kTsSlots]{};
    bool         ts_in_flight[kTsSlots]{};
    bool         ts_needs_post_signal[kTsSlots]{};
    uint32_t     ts_next_slot      = 0;
    int          last_imm_src_slot = -1;
    int          last_imm_ts_slot  = -1;
    uint64_t     last_applied_eotf_settings_gen = 0;

    bool  eotf_persistent_ready = false;
    Tex2D tex_apl;
    Tex2D tex_boost_params;
    Tex2D tex_apl_instant;
    Tex2D tex_apl_prev;
    Tex2D tex_fast_pq_nits;
    Tex2D tex_pq_frame_nits;
    Tex2D tex_pq_frame_boost;
    Tex2D tex_apl_clock;
    Tex2D tex_neural_prev;
    Tex2D tex_neural_clock;
    Tex2D tex_neural_state;
    Tex2D tex_hud_apl;

    uint32_t eotf_res_w = 0;
    uint32_t eotf_res_h = 0;
    Tex2D    tex_row_hist_count;
    Tex2D    tex_row_hist_offset10;
    Tex2D    tex_row_hist_max_nits;
    Tex2D    tex_row_meta;
    Tex2D    tex_hlpq_a;
    Tex2D    tex_hlpq_b;

    EotfIoRing eotf_io;
    Tex2D      hud_measure_copy; // Lazy non-SRV copy fallback for RunHudAplMeasureOnTarget (never thrashes eotf_io)

    // Cross-queue GPU writer fence tracking (strictly non-blocking; ZERO queue->wait() calls under FG)
    uint64_t    last_writer_queue_token = 0;
    uint64_t    last_writer_fence_val   = 0;
    bool        last_writer_needs_post_signal = false;
    uint64_t    pending_post_signal_arm_seq = 0;
    uint64_t    last_present_queue_token = 0;
    uint64_t    last_worker_queue_token  = 0;
    std::atomic<uint64_t> last_eotf_worker_qkey{ 0 };
    std::atomic<bool>     any_post_submit_pending{ false };
    std::string status_note;

    std::atomic<bool>     running_prefg{ false };
    std::atomic<bool>     running_preui_eotf{ false };
    std::atomic<uint32_t> boost_count_win{ 0 };
    std::atomic<uint32_t> present_count_win{ 0 };
    std::atomic<float>    ui_boosts_per_sec{ 0.0f };
    std::atomic<float>    ui_presents_per_sec{ 0.0f };
    std::atomic<float>    ui_gpu_pass_ms{ -1.0f };
    uint64_t              rate_window_start_ms = 0;
    std::chrono::steady_clock::time_point eotf_start_time = std::chrono::steady_clock::now();
#endif
};

// Zero-allocation per-command-list state stored in ReShade command_list private data
static_assert(kMaxTrackedConstDwords == 64, "PushedConstEntry::dirty_mask is 64 bits");
struct PushedConstEntry {
    uint32_t param      = 0;
    uint64_t dirty_mask = 0; // Bit i == 1 iff DWORD i (0..63) was written since last root-sig/reset
    std::array<uint32_t, kMaxTrackedConstDwords> values{};
};

struct RootDescEntry {
    uint32_t        param = 0;
    descriptor_type type  = descriptor_type::constant_buffer;
    buffer_range    range{};
    resource_view   view{ 0 };
};

struct __declspec(uuid("D9A17C4E-3B25-4F81-A612-8C4E91B20F37")) CmdTrack {
    bool     tracked_from_reset = false;
    uint64_t tracking_epoch = 0;
    uint8_t  cl_direct_state = 0; // 0=unknown, 1=non-direct, 2=direct (immutable per D3D12 command list)

    std::array<resource_view, kMaxTrackedRTVs> curr_rtvs{};
    std::array<uint64_t, kMaxTrackedRTVs>      curr_rtv_res{};
    uint32_t curr_rtv_count = 0;
    resource_view curr_dsv{ 0 };
    uint64_t curr_dsv_res = 0;
    resource curr_res0{ 0 };
    format curr_rtv_fmt = format::unknown;
    bool rtv_is_fullres_color = false;

    pipeline gfx_pipeline{ 0 };
    pipeline comp_pipeline{ 0 };
    pipeline rt_pipeline{ 0 };
    pipeline_stage last_bound_stage = static_cast<pipeline_stage>(0);
    bool     modified_blend_factor = false;

    static constexpr uint32_t kLocalCacheSlots = 8;
    std::array<uint64_t, kLocalCacheSlots> pipe_cache_key{};
    std::array<uint8_t, kLocalCacheSlots>  pipe_cache_flags{}; // bit 0=blended, 1=UI hash, 2=Output hash, 3=Compute PSO, 4=Video decode hash
    uint64_t pipe_cache_epoch = 0;

    bool     pending_post_tonemap = false;
    resource pending_tonemap_res{ 0 };
    format   pending_tonemap_fmt = format::unknown;

    bool     in_render_pass = false;
    bool     pending_deferred_preui = false;
    bool     pending_deferred_confirmed_3d = false;
    resource pending_deferred_res{ 0 };
    format   pending_deferred_fmt = format::unknown;
    int      pending_deferred_hook_id = 0;

    descriptor_table last_view_table{ 0 };
    uint64_t view_heap_handle = 0;
    uint64_t view_heap_gpu_beg = 0;
    uint64_t view_heap_gpu_end = 0;

    descriptor_table last_sampler_table{ 0 };
    uint64_t sampler_heap_handle = 0;
    uint64_t sampler_heap_gpu_beg = 0;
    uint64_t sampler_heap_gpu_end = 0;

    pipeline_layout gfx_root_layout{ 0 };
    std::array<descriptor_table, kMaxTrackedTableSlots> gfx_tables{};
    uint64_t gfx_table_mask = 0;
    std::array<PushedConstEntry, kMaxTrackedConstEntries> gfx_consts{};
    uint32_t gfx_const_count = 0;
    std::array<RootDescEntry, kMaxTrackedRootDescs> gfx_root_descs{};
    uint32_t gfx_root_desc_count = 0;

    pipeline_layout comp_root_layout{ 0 };
    std::array<descriptor_table, kMaxTrackedTableSlots> comp_tables{};
    uint64_t comp_table_mask = 0;
    std::array<PushedConstEntry, kMaxTrackedConstEntries> comp_consts{};
    uint32_t comp_const_count = 0;
    std::array<RootDescEntry, kMaxTrackedRootDescs> comp_root_descs{};
    uint32_t comp_root_desc_count = 0;

#if WUWA_INCLUDE_EOTF
    std::array<uint64_t, kLocalCacheSlots> view_cache_key{};
    std::array<uint64_t, kLocalCacheSlots> view_cache_res{};
    std::array<uint8_t, kLocalCacheSlots>  view_cache_hdr{};
    uint64_t view_cache_epoch = 0;

    std::array<uint64_t, 8> written_fullres_in_cmd{};
    uint32_t written_fullres_count = 0;
    std::array<uint64_t, 8> rtv_written_fullres_in_cmd{};
    uint32_t rtv_written_fullres_count = 0;
    std::array<uint64_t, 8> transitioned_fullres{};
    uint32_t transitioned_fullres_count = 0;
    bool     wrote_swapchain_bb = false;
    bool     touched_eotf_gpu_state = false;
    int      pending_src_slot = -1;
    int      pending_ts_slot = -1;
    uint64_t closed_exec_seq = 0;
    uint64_t preui_eotf_ran_on_res = 0;
    uint64_t preui_bound_bb = 0;
    bool     preui_wrote_clean_bb = false;
    bool     saw_3d_output = false;

    void MarkWritten(uint64_t res_handle) {
        if (!res_handle) return;
        for (uint32_t i = 0; i < written_fullres_count; ++i) {
            if (written_fullres_in_cmd[i] == res_handle) return;
        }
        if (written_fullres_count < static_cast<uint32_t>(written_fullres_in_cmd.size()))
            written_fullres_in_cmd[written_fullres_count++] = res_handle;
    }

    bool WasWritten(uint64_t res_handle) const {
        for (uint32_t i = 0; i < written_fullres_count; ++i) {
            if (written_fullres_in_cmd[i] == res_handle) return true;
        }
        return false;
    }

    void MarkRtvWritten(uint64_t res_handle) {
        if (!res_handle) return;
        for (uint32_t i = 0; i < rtv_written_fullres_count; ++i) {
            if (rtv_written_fullres_in_cmd[i] == res_handle) return;
        }
        if (rtv_written_fullres_count < static_cast<uint32_t>(rtv_written_fullres_in_cmd.size()))
            rtv_written_fullres_in_cmd[rtv_written_fullres_count++] = res_handle;
    }

    bool WasRtvWritten(uint64_t res_handle) const {
        for (uint32_t i = 0; i < rtv_written_fullres_count; ++i) {
            if (rtv_written_fullres_in_cmd[i] == res_handle) return true;
        }
        return false;
    }

    void MarkTransitioned(uint64_t res_handle) {
        if (!res_handle) return;
        for (uint32_t i = 0; i < transitioned_fullres_count; ++i) {
            if (transitioned_fullres[i] == res_handle) return;
        }
        if (transitioned_fullres_count < static_cast<uint32_t>(transitioned_fullres.size()))
            transitioned_fullres[transitioned_fullres_count++] = res_handle;
    }

    bool WasTransitioned(uint64_t res_handle) const {
        for (uint32_t i = 0; i < transitioned_fullres_count; ++i) {
            if (transitioned_fullres[i] == res_handle) return true;
        }
        return false;
    }
#endif

    bool IsRtvBound(uint64_t res_handle) const {
        if (!res_handle) return false;
        for (uint32_t i = 0; i < curr_rtv_count; ++i) {
            if (curr_rtv_res[i] == res_handle) return true;
        }
        return false;
    }

    void ClearDescriptorHeaps() {
        last_view_table = { 0 };
        view_heap_handle = 0;
        view_heap_gpu_beg = 0;
        view_heap_gpu_end = 0;
        last_sampler_table = { 0 };
        sampler_heap_handle = 0;
        sampler_heap_gpu_beg = 0;
        sampler_heap_gpu_end = 0;
    }

    void ResetForReuse(bool active_now, uint64_t epoch_now) {
        tracked_from_reset = active_now;
        tracking_epoch = active_now ? epoch_now : 0ull;
        curr_rtv_count = 0;
        curr_dsv = { 0 };
        curr_dsv_res = 0;
        curr_res0 = { 0 };
        curr_rtv_fmt = format::unknown;
        rtv_is_fullres_color = false;
        gfx_pipeline = { 0 };
        comp_pipeline = { 0 };
        rt_pipeline = { 0 };
        last_bound_stage = static_cast<pipeline_stage>(0);
        modified_blend_factor = false;
        pipe_cache_epoch = 0;
        pending_post_tonemap = false;
        pending_tonemap_res = { 0 };
        pending_tonemap_fmt = format::unknown;
        in_render_pass = false;
        pending_deferred_preui = false;
        pending_deferred_confirmed_3d = false;
        pending_deferred_res = { 0 };
        pending_deferred_fmt = format::unknown;
        pending_deferred_hook_id = 0;
        ClearDescriptorHeaps();
        gfx_root_layout = { 0 };
        gfx_table_mask = 0;
        gfx_const_count = 0;
        gfx_root_desc_count = 0;
        comp_root_layout = { 0 };
        comp_table_mask = 0;
        comp_const_count = 0;
        comp_root_desc_count = 0;
#if WUWA_INCLUDE_EOTF
        view_cache_epoch = 0;
        written_fullres_count = 0;
        rtv_written_fullres_count = 0;
        transitioned_fullres_count = 0;
        wrote_swapchain_bb = false;
        touched_eotf_gpu_state = false;
        pending_src_slot = -1;
        pending_ts_slot = -1;
        closed_exec_seq = 0;
        preui_eotf_ran_on_res = 0;
        preui_bound_bb = 0;
        preui_wrote_clean_bb = false;
        saw_3d_output = false;
#endif
    }
};

std::mutex g_cfg_mutex;
std::mutex g_gpu_mutex;

AddonSettings g_cfg = kDefaults;
#if WUWA_INCLUDE_EOTF
EotfConfig    g_eotf_cfg = kEotfDefaults;
#endif
GpuState g_gpu;
std::string g_loaded_preset_path;

std::atomic<effect_runtime *> g_runtime{ nullptr };
std::atomic<device *>         g_primary_device{ nullptr };
std::atomic<swapchain *>      g_primary_swapchain{ nullptr };
std::atomic<command_queue *>  g_queue{ nullptr };
std::atomic<void *>           g_main_hwnd{ nullptr };
HMODULE                       g_self_module = nullptr;

std::atomic<bool> g_bloom_active_fast{ false };
std::atomic<uint64_t> g_tracking_epoch{ 1 };
std::atomic<bool>  g_strict_3d_only_fast{ true };
std::atomic<int>   g_native_glare_step_fast{ 4 };
std::atomic<float> g_manual_native_bloom_pct_fast{ 100.0f };
std::atomic<float> g_native_bloom_scale_fast{ 1.0f };
std::atomic<bool>  g_native_bloom_scale_used_in_session{ false };
std::atomic<int>   g_native_bloom_blend_scale_state{ 0 }; // 0=unseen, 1=supported, -1=unsupported
std::atomic<bool>  g_sync_renodx_fast{ true };
std::atomic<bool>  g_sync_renodx_after_overlay_close{ false };

#if WUWA_INCLUDE_EOTF
constexpr uint32_t kVideoDecodeMaxIdleNativeFrames = 24u;    // Safety ceiling (also deterministic offline arena clearance)
constexpr uint32_t kVideoOver3dMinIdleNativeFrames = 4u;     // Bridges 24/30 FPS video cadence & Render/Present phase drift
constexpr uint64_t kVideoOver3dGraceMs             = 200ull; // Framerate-independent real-time hysteresis for UMG video over live 3D
constexpr uint64_t kVideoRecent3dWindowMs          = 250ull; // Treats video starting right after live 3D as over-3D until 2 pure non-3D video frames confirm a cutscene
std::atomic<bool> g_pause_eotf_for_standalone_addon{ false };
std::atomic<bool> g_eotf_active_fast{ true };
std::atomic<int>  g_eotf_hook_timing_fast{ 0 };
std::atomic<int>  g_eotf_hdr_input_mode_fast{ 0 };
std::atomic<uint64_t> g_eotf_settings_gen{ 1 };
std::atomic<uint64_t> g_exec_batch_seq{ 1 };
std::atomic<bool> g_enhanced_barriers_detected{ false };
std::atomic<bool> g_ran_pre_ui_eotf_this_frame{ false };
std::atomic<int>  g_fp16_preui_boost_hold_frames{ 0 };
std::atomic<int>  g_preui_eotf_idle_presents{ 0 };
std::atomic<bool> g_need_postui_hud_measure{ false };
std::atomic<bool> g_hud_apl_cleared{ true };
std::atomic<bool> g_hud_apl_clear_pending{ false };
std::atomic<bool>     g_video_mode_latched{ false };
std::atomic<bool>     g_saw_video_decode_this_frame{ false };
std::atomic<bool>     g_saw_3d_output_this_frame{ false };
std::atomic<bool>     g_video_over_3d_active{ false };
std::atomic<uint32_t> g_video_pure_frames{ 0 };
std::atomic<uint64_t> g_last_video_decode_ms{ 0 };
std::atomic<uint64_t> g_last_3d_output_ms{ 0 };
std::atomic<uint64_t> g_diag_video_logged_until_ms{ 0 };
std::atomic<uint32_t> g_video_frames_since_decode{ 0 };
#else
std::atomic<bool> g_yield_to_unified_addon{ false };
#endif
std::atomic<bool> g_renodx_module_loaded{ false };

struct NativeBloomClones {
    uint32_t ps_hash = 0;
    pipeline variants[4] = { { 0 }, { 0 }, { 0 }, { 0 } };
    pipeline scaled_variants[5] = { { 0 }, { 0 }, { 0 }, { 0 }, { 0 } }; // 0=Vanilla, 1..4=25..100% Eye-Glare with OMSetBlendFactor
    bool     supports_blend_scale = false;
};

std::shared_mutex            g_pipe_mutex;
std::unordered_set<uint64_t> g_blended_pipelines;
std::unordered_set<uint64_t> g_ui_hash_pipelines;
std::unordered_set<uint64_t> g_output_hash_pipelines;
std::unordered_set<uint64_t> g_compute_pipelines;
#if WUWA_INCLUDE_EOTF
std::unordered_map<uint64_t, uint32_t> g_video_hash_pipelines;
#endif
std::atomic<uint64_t>        g_pipe_cache_epoch{ 1 };

std::shared_mutex                             g_native_bloom_mutex;
std::unordered_map<uint64_t, NativeBloomClones> g_native_bloom_psos;
std::atomic<uint64_t> g_native_bloom_fast_handle{ 0 };
std::atomic<uint32_t> g_native_bloom_last_hash{ 0 };
std::atomic<bool>     g_native_bloom_used_this_frame{ false };
std::atomic<bool>     g_native_bloom_used_display{ false };

std::atomic<bool>     g_ran_pre_ui_this_frame{ false };
std::atomic<bool>     g_ran_prefg_bloom_this_frame{ false };
std::atomic<bool>     g_saw_3d_bloom_this_frame{ false };
std::atomic<bool>     g_saw_3d_bloom_since_present{ false };
std::atomic<int>      g_presents_without_3d_bloom{ 0 };
std::atomic<bool>     g_preui_bloom_ran_on_render_thread{ false };
std::atomic<bool>     g_bloom_ran_since_present{ false };
#if WUWA_INCLUDE_EOTF
std::atomic<uint64_t> g_last_bloom_ring_slot_gen{ 0 };
std::atomic<int>      g_flight_last_hook_path{ -1 };
#endif
std::atomic<bool>     g_saw_ui_this_frame{ false };
std::atomic<bool>     g_pre_ui_seen_in_session{ false };
std::atomic<int>      g_missed_pre_ui_presents{ 0 };
std::atomic<int>      g_native_bloom_idle_presents{ 0 };
std::atomic<uint64_t> g_frame_scene_res{ 0 };
std::atomic<uint32_t> g_frame_scene_fmt{ 0 };
std::atomic<int>      g_hook_path_id{ 0 }; // 0=Waiting, 1=Post-Tonemap, 2=Pre-UI UI Hash, 3=Pre-UI Blend, 4=Present, 5=Skipped, 6=Pre-UI Ring, 7=Pre-FG 1x

void SetBloomHookPath(int path_id);

thread_local bool t_in_addon_dispatch = false;

struct ScopedAddonDispatch {
    bool prev;
    ScopedAddonDispatch() noexcept : prev(t_in_addon_dispatch) { t_in_addon_dispatch = true; }
    ~ScopedAddonDispatch() noexcept { t_in_addon_dispatch = prev; }
};

// RenoDX live sync state (protected by g_cfg_mutex; separated from user manual sliders)
PresetSnapshot g_prev_snapshots[3];
bool  g_snapshots_initialized = false;
int   g_active_preset_idx = 0;
char  g_active_section[64] = "renodx-preset1";
bool  g_found_renodx_keys = false;
bool  g_renodx_has_peak = false;
bool  g_renodx_has_paper_white = false;
bool  g_renodx_has_ui_nits = false;
bool  g_renodx_has_gamma = false;
bool  g_renodx_has_bloom = false;
float g_renodx_peak_nits = fo32_runtime::kMonitorDefaultRollOffNits;
float g_renodx_paper_white_nits = 203.0f;
float g_renodx_ui_nits = 203.0f;
int   g_renodx_preui_gamma = 1;
float g_renodx_bloom_pct = 100.0f;
std::chrono::steady_clock::time_point g_last_sync_time{};

// Hotkey runtime state (canonical echo-deduplicated dual-edge tracker from fo32_runtime)
std::atomic<int64_t> g_hotkey_active_until_ms{ 0 };
fo32_runtime::HotkeyEdgeTracker g_hk_bloom_tracker{};
#if WUWA_INCLUDE_EOTF
fo32_runtime::HotkeyEdgeTracker g_hk_eotf_tracker{};
#endif
std::atomic<bool> g_overlay_open{ false };
std::atomic<bool> g_overlay_text_input_active{ false };
std::atomic<bool> g_overlay_text_tracker_registered{ false };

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

// ============================================================================
// Module Cross-Lock & Active State Helpers
// ============================================================================

inline bool IsD3D12Device(device *dev) {
    return dev != nullptr && dev->get_api() == device_api::d3d12;
}

inline bool IsPrimaryDevice(device *dev) {
    if (!IsD3D12Device(dev)) return false;
    device *p = g_primary_device.load(std::memory_order_acquire);
    return (p == nullptr || p == dev);
}

inline void RefreshNativeBloomScaleFast() {
    const bool renodx_loaded = g_renodx_module_loaded.load(std::memory_order_acquire);
    const float scale = renodx_loaded
        ? 1.0f
        : (std::clamp(g_manual_native_bloom_pct_fast.load(std::memory_order_acquire), 0.0f, 200.0f) * 0.01f);
    g_native_bloom_scale_fast.store(scale, std::memory_order_release);
}

void RefreshModuleCrossLocks() {
    g_renodx_module_loaded.store(
        GetModuleHandleW(L"renodx-wutheringwaves.addon64") != nullptr,
        std::memory_order_release);
    RefreshNativeBloomScaleFast();
#if WUWA_INCLUDE_EOTF
    const HMODULE mod = GetModuleHandleW(L"FO32U2P_EOTF_PreFG.addon64");
    const bool standalone_eotf_present = (mod != nullptr && mod != g_self_module);
    g_pause_eotf_for_standalone_addon.store(standalone_eotf_present, std::memory_order_release);
#else
    const HMODULE mod = GetModuleHandleW(L"WuWa_GlareBloom_EOTF.addon64");
    const bool unified_present = (mod != nullptr && mod != g_self_module);
    g_yield_to_unified_addon.store(unified_present, std::memory_order_release);
#endif
}

inline bool YieldedToUnified() {
#if WUWA_INCLUDE_EOTF
    return false;
#else
    return g_yield_to_unified_addon.load(std::memory_order_acquire);
#endif
}

inline bool ComputeBloomActive(const AddonSettings &cfg) {
    return cfg.enable_bloom &&
           (cfg.bloom_intensity > 0.0001f || cfg.vfx_emissive_bleed > 0.001f);
}

inline bool IsSdrColorFormat(format fmt) {
    const format nf = NormalizeColorViewFormat(fmt);
    return nf == format::r8g8b8a8_unorm ||
           nf == format::b8g8r8a8_unorm ||
           nf == format::r8g8b8a8_unorm_srgb ||
           nf == format::b8g8r8a8_unorm_srgb;
}

inline color_space ResolveSwapchainColorSpace() {
    color_space cs = static_cast<color_space>(g_gpu.bb_color_space.load(std::memory_order_acquire));
    if (cs == color_space::unknown) {
        const auto out_cs = static_cast<color_space>(g_gpu.dxgi_output_cs_fallback.load(std::memory_order_acquire));
        if (out_cs != color_space::unknown)
            cs = out_cs;
    }
    return cs;
}

inline bool ComputeSwapchainIsHdr(color_space cs, format bb_fmt) {
    if (cs == color_space::srgb || cs == color_space::hdr10_hlg)
        return false;
    if (bb_fmt != format::unknown && !IsSwapchainHdrFormat(bb_fmt))
        return false;
    return true;
}

inline bool IsTrackedSwapchainBackbufferFast(uint64_t rh) {
    if (!rh) return false;
    const uint32_t cnt = g_gpu.bb_handle_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < cnt && i < 16u; ++i) {
        if (g_gpu.bb_handles[i].load(std::memory_order_relaxed) == rh)
            return true;
    }
    return false;
}

#if WUWA_INCLUDE_EOTF
inline int ResolveEffectiveEotfInputMode(format fmt, int hdr_signal_mode) {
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

inline bool EotfDisplaySupportsHdr() {
    const int hdr_mode = g_eotf_hdr_input_mode_fast.load(std::memory_order_acquire);
    if (hdr_mode != 0) {
        const format bb_fmt = static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire));
        return bb_fmt == format::unknown || IsSwapchainHdrFormat(bb_fmt);
    }
    return g_gpu.bb_is_hdr.load(std::memory_order_acquire);
}

inline bool EotfPausedForStandalone() {
    return g_pause_eotf_for_standalone_addon.load(std::memory_order_acquire);
}

inline bool EotfActive() {
    return !EotfPausedForStandalone() &&
           g_eotf_active_fast.load(std::memory_order_acquire) &&
           EotfDisplaySupportsHdr();
}

inline bool EotfPreUIActive() {
    return EotfActive() && (g_eotf_hook_timing_fast.load(std::memory_order_acquire) == 2);
}
#endif

inline bool BloomActive() {
    return !YieldedToUnified() && g_bloom_active_fast.load(std::memory_order_acquire);
}

inline bool TrackingActive() {
    if (t_in_addon_dispatch || YieldedToUnified())
        return false;
#if WUWA_INCLUDE_EOTF
    if (g_bloom_active_fast.load(std::memory_order_acquire))
        return true;
    if (!EotfActive())
        return false;
    const int timing = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
    return (timing == 0 || timing == 2);
#else
    return g_bloom_active_fast.load(std::memory_order_acquire);
#endif
}

inline bool IsTrackValid(const CmdTrack *tr) {
    return tr != nullptr &&
           tr->tracked_from_reset &&
           tr->tracking_epoch == g_tracking_epoch.load(std::memory_order_acquire);
}

void RefreshFastConfigAtomicsLocked() {
    const bool prev_tracking =
        g_bloom_active_fast.load(std::memory_order_relaxed)
#if WUWA_INCLUDE_EOTF
        || ((g_eotf_active_fast.load(std::memory_order_relaxed) && EotfDisplaySupportsHdr()) &&
            (g_eotf_hook_timing_fast.load(std::memory_order_relaxed) == 0 ||
             g_eotf_hook_timing_fast.load(std::memory_order_relaxed) == 2))
#endif
        ;
    const bool new_bloom = ComputeBloomActive(g_cfg);
    g_bloom_active_fast.store(new_bloom, std::memory_order_release);
    g_strict_3d_only_fast.store(g_cfg.strict_3d_only, std::memory_order_release);
    g_native_glare_step_fast.store(g_cfg.native_ue4_glare_step, std::memory_order_release);
    g_manual_native_bloom_pct_fast.store(std::clamp(g_cfg.native_bloom_intensity, 0.0f, 200.0f), std::memory_order_release);
    g_sync_renodx_fast.store(g_cfg.sync_renodx, std::memory_order_release);
    RefreshNativeBloomScaleFast();
#if WUWA_INCLUDE_EOTF
    const bool new_eotf = ComputeEotfNeed(g_eotf_cfg);
    const int new_timing = g_eotf_cfg.hook_timing;
    g_eotf_active_fast.store(new_eotf, std::memory_order_release);
    g_eotf_hook_timing_fast.store(new_timing, std::memory_order_release);
    g_eotf_hdr_input_mode_fast.store(g_eotf_cfg.hdr_input_mode, std::memory_order_release);
    const bool new_eotf_live = new_eotf && EotfDisplaySupportsHdr();
    const bool now_tracking = new_bloom || (new_eotf_live && (new_timing == 0 || new_timing == 2));
#else
    const bool now_tracking = new_bloom;
#endif
    if (prev_tracking != now_tracking)
        g_tracking_epoch.fetch_add(1, std::memory_order_acq_rel);
}

inline float EffectivePeakNitsLocked() {
    if (g_cfg.sync_renodx && g_renodx_has_peak)
        return g_renodx_peak_nits;
#if WUWA_INCLUDE_EOTF
    return std::clamp(g_eotf_cfg.boost_roll_off, 200.0f, fo32_runtime::kMonitorMaxNits);
#else
    return g_cfg.peak_nits;
#endif
}

inline float EffectivePaperWhiteNitsLocked() {
    return (g_cfg.sync_renodx && g_renodx_has_paper_white) ? g_renodx_paper_white_nits : g_cfg.paper_white_nits;
}

inline float EffectiveUINitsLocked() {
    return (g_cfg.sync_renodx && g_renodx_has_ui_nits) ? g_renodx_ui_nits : g_cfg.ui_nits;
}

inline int EffectivePreUIGammaLocked() {
    return (g_cfg.sync_renodx && g_renodx_has_gamma) ? g_renodx_preui_gamma : g_cfg.pre_ui_gamma;
}

inline float EffectiveBloomThresholdNitsLocked() {
    return g_cfg.auto_scale_from_paper_white
        ? (std::max)(EffectivePaperWhiteNitsLocked() * 0.85f, 1.0f)
        : (std::max)(g_cfg.bloom_threshold_nits, 1.0f);
}

#if WUWA_INCLUDE_EOTF
inline float EffectiveEotfRollOffNitsLocked() {
    if (g_cfg.sync_renodx && g_renodx_has_peak)
        return std::clamp(g_renodx_peak_nits, 0.0f, fo32_runtime::kMonitorMaxNits);
    return std::clamp(g_eotf_cfg.boost_roll_off, 0.0f, fo32_runtime::kMonitorMaxNits);
}
#endif

// ============================================================================
// Keyboard / Hotkey Helpers (GetKeyName & IsGameWindowFocused from fo32_runtime)
// ============================================================================

using fo32_runtime::GetKeyName;
using fo32_runtime::IsGameWindowFocused;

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

// ============================================================================
// Preset-First Atomic INI Persistence & RenoDX Sync (helpers from fo32_runtime)
// ============================================================================

std::vector<std::pair<std::string, std::string>> SerializeGlarePairs(const AddonSettings &c) {
    return {
        { "EnableBloom",             FormatBoolIni(c.enable_bloom) },
        { "Strict3DOnly",            FormatBoolIni(c.strict_3d_only) },
        { "SyncRenoDX",              FormatBoolIni(c.sync_renodx) },
        { "AutoScaleFromPaperWhite", FormatBoolIni(c.auto_scale_from_paper_white) },
        { "PresetMode",              FormatIntIni(c.preset_mode) },
        { "PeakNits",                FormatFloatIni(c.peak_nits) },
        { "PaperWhiteNits",          FormatFloatIni(c.paper_white_nits) },
        { "UINits",                  FormatFloatIni(c.ui_nits) },
        { "PreUIGamma",              FormatIntIni(c.pre_ui_gamma) },
        { "PeakShoulderStart",       FormatFloatIni(c.peak_shoulder_start) },
        { "BloomIntensity",          FormatFloatIni(c.bloom_intensity) },
        { "GlareBlend",              FormatFloatIni(c.glare_blend) },
        { "OcularPSFCurve",          FormatFloatIni(c.ocular_psf_curve) },
        { "BloomThresholdNits",      FormatFloatIni(c.bloom_threshold_nits) },
        { "SoftKnee",                FormatFloatIni(c.soft_knee) },
        { "GlareScatterRadius",      FormatFloatIni(c.glare_scatter_radius) },
        { "BloomSaturation",         FormatFloatIni(c.bloom_saturation) },
        { "FireflySuppression",      FormatFloatIni(c.firefly_suppression) },
        { "VFXEmissiveBleed",        FormatFloatIni(c.vfx_emissive_bleed) },
        { "NativeUE4GlareStep",      FormatIntIni(c.native_ue4_glare_step) },
        { "NativeBloomIntensity",    FormatFloatIni(c.native_bloom_intensity) },
        { "HotkeyBloom",             FormatIntIni(c.hotkey_bloom) }
    };
}

void ApplyGlareKeyValue(const std::string &key, const std::string &val, AddonSettings &c) {
    if      (key == "EnableBloom")             c.enable_bloom = ParseIniBool(val, c.enable_bloom);
    else if (key == "Strict3DOnly")            c.strict_3d_only = ParseIniBool(val, c.strict_3d_only);
    else if (key == "SyncRenoDX")              c.sync_renodx = ParseIniBool(val, c.sync_renodx);
    else if (key == "AutoScaleFromPaperWhite") c.auto_scale_from_paper_white = ParseIniBool(val, c.auto_scale_from_paper_white);
    else if (key == "PresetMode")              c.preset_mode = std::clamp(ParseIniInt(val, c.preset_mode), 0, 3);
    else if (key == "PeakNits")                c.peak_nits = std::clamp(ParseIniFloat(val, c.peak_nits), 200.0f, 4000.0f);
    else if (key == "PaperWhiteNits")          c.paper_white_nits = std::clamp(ParseIniFloat(val, c.paper_white_nits), 80.0f, 1000.0f);
    else if (key == "UINits")                  c.ui_nits = std::clamp(ParseIniFloat(val, c.ui_nits), 48.0f, 1000.0f);
    else if (key == "PreUIGamma")              c.pre_ui_gamma = std::clamp(ParseIniInt(val, c.pre_ui_gamma), 0, 2);
    else if (key == "PeakShoulderStart")       c.peak_shoulder_start = std::clamp(ParseIniFloat(val, c.peak_shoulder_start), 0.70f, 1.00f);
    else if (key == "BloomIntensity")          c.bloom_intensity = std::clamp(ParseIniFloat(val, c.bloom_intensity), 0.0f, 1.0f);
    else if (key == "GlareBlend")              c.glare_blend = std::clamp(ParseIniFloat(val, c.glare_blend), 0.0f, 1.0f);
    else if (key == "OcularPSFCurve")          c.ocular_psf_curve = std::clamp(ParseIniFloat(val, c.ocular_psf_curve), 0.0f, 1.0f);
    else if (key == "BloomThresholdNits")      c.bloom_threshold_nits = std::clamp(ParseIniFloat(val, c.bloom_threshold_nits), 50.0f, 2000.0f);
    else if (key == "SoftKnee")                c.soft_knee = std::clamp(ParseIniFloat(val, c.soft_knee), 0.0f, 1.0f);
    else if (key == "GlareScatterRadius")      c.glare_scatter_radius = std::clamp(ParseIniFloat(val, c.glare_scatter_radius), 0.50f, 3.00f);
    else if (key == "BloomSaturation")         c.bloom_saturation = std::clamp(ParseIniFloat(val, c.bloom_saturation), 0.0f, 2.0f);
    else if (key == "FireflySuppression")      c.firefly_suppression = std::clamp(ParseIniFloat(val, c.firefly_suppression), 0.0f, 1.0f);
    else if (key == "VFXEmissiveBleed")        c.vfx_emissive_bleed = std::clamp(ParseIniFloat(val, c.vfx_emissive_bleed), 0.0f, 1.0f);
    else if (key == "NativeUE4GlareStep")      c.native_ue4_glare_step = std::clamp(ParseIniInt(val, c.native_ue4_glare_step), 0, 4);
    else if (key == "NativeBloomIntensity")    c.native_bloom_intensity = std::clamp(ParseIniFloat(val, c.native_bloom_intensity), 0.0f, 200.0f);
    else if (key == "HotkeyBloom")             c.hotkey_bloom = std::clamp(ParseIniInt(val, c.hotkey_bloom), 0, 255);
}

#if WUWA_INCLUDE_EOTF
std::vector<std::pair<std::string, std::string>> SerializeEotfPairs(const EotfConfig &c) {
    return fo32_runtime::SerializeEotfConfigPairs(c);
}

void RecordEotfFlightEvent(const char *fmt, ...);
void ResetEotfCycleOnSettingTransition(bool prev_active, bool new_active, int prev_timing, int new_timing);
#endif // WUWA_INCLUDE_EOTF

struct PendingSettingsSave {
    std::string                  preset_path;
    std::vector<IniSectionBlock> blocks;
    bool                         reset_eotf_cycle = false;
    bool                         prev_eotf_active = false;
    bool                         new_eotf_active  = false;
    int                          prev_eotf_timing = 0;
    int                          new_eotf_timing  = 0;
};

void DispatchPendingSettingsSave(effect_runtime * /*runtime*/, PendingSettingsSave &&job, bool coalesce_drag) {
#if WUWA_INCLUDE_EOTF
    if (job.reset_eotf_cycle)
        ResetEotfCycleOnSettingTransition(job.prev_eotf_active, job.new_eotf_active,
                                          job.prev_eotf_timing, job.new_eotf_timing);
#endif
    if (!job.preset_path.empty()) {
        fo32_runtime::EnqueueAtomicIniSectionsAsync(job.preset_path, job.blocks, coalesce_drag);
    } else {
        for (const auto &blk : job.blocks) {
            for (const auto &kv : blk.pairs)
                reshade::set_config_value(nullptr, blk.name, kv.first.c_str(), kv.second.c_str());
        }
    }
}

void LoadSettings(effect_runtime *runtime) {
    bool reset_eotf_cycle = false;
    bool prev_active_copy = false;
    bool new_active_copy  = false;
    int  prev_timing_copy = 0;
    int  new_timing_copy  = 0;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        const AddonSettings prev_glare_cfg = g_cfg;
#if WUWA_INCLUDE_EOTF
        const EotfConfig prev_eotf_cfg = g_eotf_cfg;
        prev_active_copy = ComputeEotfNeed(prev_eotf_cfg);
        prev_timing_copy = prev_eotf_cfg.hook_timing;
#endif
        AddonSettings glare_loaded = kDefaults;
        const auto glare_pairs = SerializeGlarePairs(kDefaults);
        for (const auto &kv : glare_pairs) {
            char buf[128] = {};
            size_t sz = sizeof(buf);
            if (reshade::get_config_value(nullptr, kConfigSection, kv.first.c_str(), buf, &sz))
                ApplyGlareKeyValue(kv.first, buf, glare_loaded);
        }

#if WUWA_INCLUDE_EOTF
        EotfConfig eotf_loaded = kEotfDefaults;
        bool global_loaded_boost_rolloff = false;
        const auto eotf_pairs = SerializeEotfPairs(kEotfDefaults);
        for (const auto &kv : eotf_pairs) {
            char buf[128] = {};
            size_t sz = sizeof(buf);
            if (reshade::get_config_value(nullptr, kEotfConfigSection, kv.first.c_str(), buf, &sz)) {
                if (kv.first == "BoostRollOff") global_loaded_boost_rolloff = true;
                ApplyEotfKeyValue(kv.first, buf, eotf_loaded);
            }
        }
#endif

        bool preset_loaded_peak_nits = false;
        bool preset_loaded_boost_rolloff = false;
        const std::string preset_path = GetPresetPathString(runtime);
        if (!preset_path.empty()) {
            const auto glare_map = ReadIniSectionFromFile(preset_path, kConfigSection);
            for (const auto &kv : glare_map) {
                if (kv.first == "PeakNits") preset_loaded_peak_nits = true;
                ApplyGlareKeyValue(kv.first, kv.second, glare_loaded);
            }

#if WUWA_INCLUDE_EOTF
            const auto eotf_map = ReadIniSectionFromFile(preset_path, kEotfConfigSection);
            for (const auto &kv : eotf_map) {
                if (kv.first == "BoostRollOff") preset_loaded_boost_rolloff = true;
                ApplyEotfKeyValue(kv.first, kv.second, eotf_loaded);
            }
#endif
            g_loaded_preset_path = preset_path;
        } else {
            g_loaded_preset_path.clear();
        }
        (void)preset_loaded_peak_nits;
        (void)preset_loaded_boost_rolloff;

        g_cfg = glare_loaded;
#if WUWA_INCLUDE_EOTF
        if (!preset_loaded_boost_rolloff && preset_loaded_peak_nits) {
            eotf_loaded.boost_roll_off = std::clamp(g_cfg.peak_nits, 0.0f, fo32_runtime::kMonitorMaxNits);
        } else if (!preset_loaded_boost_rolloff && !global_loaded_boost_rolloff &&
                   std::fabs(g_cfg.peak_nits - kDefaults.peak_nits) > 1e-2f) {
            eotf_loaded.boost_roll_off = std::clamp(g_cfg.peak_nits, 0.0f, fo32_runtime::kMonitorMaxNits);
        } else {
            g_cfg.peak_nits = std::clamp(eotf_loaded.boost_roll_off, 200.0f, fo32_runtime::kMonitorMaxNits);
        }
        g_eotf_cfg = eotf_loaded;
        new_active_copy = ComputeEotfNeed(g_eotf_cfg);
        new_timing_copy = g_eotf_cfg.hook_timing;
        reset_eotf_cycle = (!prev_active_copy && new_active_copy) || (prev_timing_copy != new_timing_copy);
        const bool eotf_render_changed =
            !fo32_runtime::EotfRenderSettingsEqual(prev_eotf_cfg, g_eotf_cfg) ||
            prev_glare_cfg.sync_renodx != g_cfg.sync_renodx ||
            prev_glare_cfg.preset_mode != g_cfg.preset_mode ||
            prev_glare_cfg.pre_ui_gamma != g_cfg.pre_ui_gamma ||
            std::fabs(prev_glare_cfg.ui_nits - g_cfg.ui_nits) > 0.01f;
        if (eotf_render_changed)
            g_eotf_settings_gen.fetch_add(1, std::memory_order_release);
#else
        (void)prev_glare_cfg;
#endif
        RefreshFastConfigAtomicsLocked();
    }
#if WUWA_INCLUDE_EOTF
    if (reset_eotf_cycle)
        ResetEotfCycleOnSettingTransition(prev_active_copy, new_active_copy,
                                          prev_timing_copy, new_timing_copy);
#else
    (void)reset_eotf_cycle;
    (void)prev_active_copy;
    (void)new_active_copy;
    (void)prev_timing_copy;
    (void)new_timing_copy;
#endif
}

PendingSettingsSave PrepareSaveSettingsLocked(effect_runtime *runtime,
                                              const AddonSettings &prev_glare_cfg
#if WUWA_INCLUDE_EOTF
                                              , const EotfConfig &prev_eotf_cfg
#endif
                                              ) {
#if WUWA_INCLUDE_EOTF
    g_cfg.peak_nits = std::clamp(g_eotf_cfg.boost_roll_off, 200.0f, fo32_runtime::kMonitorMaxNits);
    const bool eotf_render_changed =
        !fo32_runtime::EotfRenderSettingsEqual(prev_eotf_cfg, g_eotf_cfg) ||
        prev_glare_cfg.sync_renodx != g_cfg.sync_renodx ||
        prev_glare_cfg.preset_mode != g_cfg.preset_mode ||
        prev_glare_cfg.pre_ui_gamma != g_cfg.pre_ui_gamma ||
        std::fabs(prev_glare_cfg.ui_nits - g_cfg.ui_nits) > 0.01f;
    if (eotf_render_changed)
        g_eotf_settings_gen.fetch_add(1, std::memory_order_release);
#else
    (void)prev_glare_cfg;
#endif
    RefreshFastConfigAtomicsLocked();

    PendingSettingsSave job{};
    job.preset_path = GetPresetPathString(runtime);
    job.blocks.push_back({ kConfigSection, SerializeGlarePairs(g_cfg) });
#if WUWA_INCLUDE_EOTF
    job.blocks.push_back({ kEotfConfigSection, SerializeEotfPairs(g_eotf_cfg) });
    job.prev_eotf_active = ComputeEotfNeed(prev_eotf_cfg);
    job.new_eotf_active  = ComputeEotfNeed(g_eotf_cfg);
    job.prev_eotf_timing = prev_eotf_cfg.hook_timing;
    job.new_eotf_timing  = g_eotf_cfg.hook_timing;
    job.reset_eotf_cycle = (!job.prev_eotf_active && job.new_eotf_active) ||
                           (job.prev_eotf_timing != job.new_eotf_timing);
#endif
    return job;
}

template <typename T>
bool ReadGlobalIni(const char *section, const char *key, T &val) {
    return reshade::get_config_value(nullptr, section, key, val);
}

PresetSnapshot ReadPresetSection(const char *section) {
    PresetSnapshot s;
    float tmp = 0.0f;
    if (ReadGlobalIni(section, "ToneMapPeakNits", tmp) && std::isfinite(tmp)) {
        s.has_peak = true;
        s.peak = tmp;
    }
    if (ReadGlobalIni(section, "ToneMapGameNits", tmp) && std::isfinite(tmp)) {
        s.has_paper_white = true;
        s.paper_white = tmp;
    }
    if (ReadGlobalIni(section, "ToneMapUINits", tmp) && std::isfinite(tmp)) {
        s.has_ui_nits = true;
        s.ui_nits = tmp;
    }
    s.has_swapchain_gamma = ReadGlobalIni(section, "SwapChainGammaCorrection", s.swapchain_gamma);
    s.has_scene_gamma = ReadGlobalIni(section, "GammaCorrection", s.scene_gamma);
    if (ReadGlobalIni(section, "WuWaBloom", tmp) && std::isfinite(tmp)) {
        s.has_bloom = true;
        s.bloom = std::clamp(tmp, 0.0f, 100.0f);
    }

    // Fold additional common RenoDX controls into extra_sig so Auto preset mode detects edits cleanly
    uint32_t sig = 2166136261u;
    auto mix_float_key = [&](const char *k) {
        float v = 0.0f;
        if (ReadGlobalIni(section, k, v)) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            sig = (sig ^ (bits + 1u)) * 16777619u;
        }
    };
    mix_float_key("ToneMapType");
    mix_float_key("ToneMapVideoNits");
    mix_float_key("ColorGradeExposure");
    mix_float_key("ColorGradeHighlights");
    s.extra_sig = sig;
    s.valid = s.has_peak || s.has_paper_white || s.has_ui_nits || s.has_swapchain_gamma || s.has_scene_gamma || s.has_bloom;
    return s;
}

bool SnapshotChanged(const PresetSnapshot &a, const PresetSnapshot &b) {
    if (a.valid != b.valid ||
        a.has_peak != b.has_peak ||
        a.has_paper_white != b.has_paper_white ||
        a.has_ui_nits != b.has_ui_nits ||
        a.has_swapchain_gamma != b.has_swapchain_gamma ||
        a.has_scene_gamma != b.has_scene_gamma ||
        a.has_bloom != b.has_bloom ||
        a.extra_sig != b.extra_sig)
        return true;
    if (!a.valid) return false;
    return (a.has_peak && std::fabs(a.peak - b.peak) > 0.01f) ||
           (a.has_paper_white && std::fabs(a.paper_white - b.paper_white) > 0.01f) ||
           (a.has_ui_nits && std::fabs(a.ui_nits - b.ui_nits) > 0.01f) ||
           (a.has_swapchain_gamma && a.swapchain_gamma != b.swapchain_gamma) ||
           (a.has_scene_gamma && a.scene_gamma != b.scene_gamma) ||
           (a.has_bloom && std::fabs(a.bloom - b.bloom) > 0.01f);
}

void UpdateRenoDXSyncLocked(bool force_now = false) {
    auto now = std::chrono::steady_clock::now();
    if (!force_now && g_snapshots_initialized) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_last_sync_time).count() < 100) {
            RefreshFastConfigAtomicsLocked();
            return;
        }
    }
    g_last_sync_time = now;

    PresetSnapshot chosen;
    const char *chosen_name = kPresetSections[0];

    if (g_cfg.preset_mode >= 1 && g_cfg.preset_mode <= 3) {
        g_active_preset_idx = g_cfg.preset_mode - 1;
        chosen_name = kPresetSections[g_active_preset_idx];
        for (int i = 0; i < 3; ++i)
            g_prev_snapshots[i] = ReadPresetSection(kPresetSections[i]);
        chosen = g_prev_snapshots[g_active_preset_idx];
        g_snapshots_initialized = true;
    } else {
        PresetSnapshot curr[3];
        for (int i = 0; i < 3; ++i)
            curr[i] = ReadPresetSection(kPresetSections[i]);

        if (!g_snapshots_initialized) {
            for (int i = 0; i < 3; ++i) g_prev_snapshots[i] = curr[i];
            g_snapshots_initialized = true;
            g_active_preset_idx = 0;
            if (!curr[0].valid) {
                for (int i = 1; i < 3; ++i) {
                    if (curr[i].valid) { g_active_preset_idx = i; break; }
                }
            }
        } else {
            for (int i = 0; i < 3; ++i) {
                if (curr[i].valid && SnapshotChanged(curr[i], g_prev_snapshots[i]))
                    g_active_preset_idx = i;
                g_prev_snapshots[i] = curr[i];
            }
        }

        chosen = curr[g_active_preset_idx];
        chosen_name = kPresetSections[g_active_preset_idx];
        if (!chosen.valid) {
            for (int i = 0; i < 3; ++i) {
                if (curr[i].valid) { chosen = curr[i]; chosen_name = kPresetSections[i]; break; }
            }
        }
    }

    // Per-key fallback to global [renodx] section ONLY for missing keys (never silent hardcoded 1080/406/500!)
    const PresetSnapshot base_renodx = ReadPresetSection("renodx");
    if (!chosen.valid && base_renodx.valid) {
        chosen = base_renodx;
        chosen_name = "renodx";
    } else if (base_renodx.valid) {
        if (!chosen.has_peak && base_renodx.has_peak) { chosen.has_peak = true; chosen.peak = base_renodx.peak; }
        if (!chosen.has_paper_white && base_renodx.has_paper_white) { chosen.has_paper_white = true; chosen.paper_white = base_renodx.paper_white; }
        if (!chosen.has_ui_nits && base_renodx.has_ui_nits) { chosen.has_ui_nits = true; chosen.ui_nits = base_renodx.ui_nits; }
        if (!chosen.has_swapchain_gamma && base_renodx.has_swapchain_gamma) { chosen.has_swapchain_gamma = true; chosen.swapchain_gamma = base_renodx.swapchain_gamma; }
        if (!chosen.has_scene_gamma && base_renodx.has_scene_gamma) { chosen.has_scene_gamma = true; chosen.scene_gamma = base_renodx.scene_gamma; }
        if (!chosen.has_bloom && base_renodx.has_bloom) { chosen.has_bloom = true; chosen.bloom = base_renodx.bloom; }
        chosen.valid = chosen.has_peak || chosen.has_paper_white || chosen.has_ui_nits || chosen.has_swapchain_gamma || chosen.has_scene_gamma || chosen.has_bloom;
    }

#if WUWA_INCLUDE_EOTF
    const float prev_peak = g_renodx_peak_nits;
    const float prev_ui   = g_renodx_ui_nits;
    const int   prev_gam  = g_renodx_preui_gamma;
    const bool  prev_hp   = g_renodx_has_peak;
    const bool  prev_hu   = g_renodx_has_ui_nits;
    const bool  prev_hg   = g_renodx_has_gamma;
#endif
    g_found_renodx_keys = chosen.valid;
    g_renodx_has_peak = chosen.has_peak;
    g_renodx_has_paper_white = chosen.has_paper_white;
    g_renodx_has_ui_nits = chosen.has_ui_nits;
    g_renodx_has_gamma = chosen.has_swapchain_gamma || chosen.has_scene_gamma;
    g_renodx_has_bloom = chosen.has_bloom;
    std::snprintf(g_active_section, sizeof(g_active_section), "%s", chosen_name);

    if (chosen.has_peak)
        g_renodx_peak_nits = std::clamp(chosen.peak, 200.0f, fo32_runtime::kMonitorMaxNits);
    if (chosen.has_paper_white)
        g_renodx_paper_white_nits = std::clamp(chosen.paper_white, 80.0f, 1000.0f);
    if (chosen.has_ui_nits)
        g_renodx_ui_nits = std::clamp(chosen.ui_nits, 48.0f, 1000.0f);
    if (chosen.has_swapchain_gamma)
        g_renodx_preui_gamma = std::clamp(chosen.swapchain_gamma, 0, 2);
    else if (chosen.has_scene_gamma)
        g_renodx_preui_gamma = std::clamp(chosen.scene_gamma, 0, 2);
    if (chosen.has_bloom)
        g_renodx_bloom_pct = std::clamp(chosen.bloom, 0.0f, 100.0f);
    else
        g_renodx_bloom_pct = 100.0f;

#if WUWA_INCLUDE_EOTF
    if (g_cfg.sync_renodx &&
        (prev_hp != g_renodx_has_peak || prev_hu != g_renodx_has_ui_nits || prev_hg != g_renodx_has_gamma ||
         std::fabs(prev_peak - g_renodx_peak_nits) > 0.01f ||
         std::fabs(prev_ui - g_renodx_ui_nits) > 0.01f ||
         prev_gam != g_renodx_preui_gamma)) {
        g_eotf_settings_gen.fetch_add(1, std::memory_order_release);
    }
#endif
    RefreshFastConfigAtomicsLocked();
}

void UpdateRenoDXSync(bool force_now = false) {
    std::lock_guard<std::mutex> lock(g_cfg_mutex);
    UpdateRenoDXSyncLocked(force_now);
}

void ProcessHotkeys(effect_runtime *runtime) {
    if (!runtime || YieldedToUnified()) return;

    int hk_bloom = 0;
#if WUWA_INCLUDE_EOTF
    int hk_eotf = 0;
#endif
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        hk_bloom = g_cfg.hotkey_bloom;
#if WUWA_INCLUDE_EOTF
        hk_eotf = g_eotf_cfg.hotkey_eotf;
#endif
    }

    const bool overlay_open = g_overlay_open.load(std::memory_order_acquire);
    const bool suppress_input = overlay_open && g_overlay_text_input_active.load(std::memory_order_acquire);
    if (fo32_runtime::HotkeyEdgeTracker::SteadyNowMs() < g_hotkey_active_until_ms.load(std::memory_order_acquire)) {
        g_hk_bloom_tracker.Sync(runtime, hk_bloom, overlay_open);
#if WUWA_INCLUDE_EOTF
        g_hk_eotf_tracker.Sync(runtime, hk_eotf, overlay_open);
#endif
        return;
    }

    const bool trig_bloom = g_hk_bloom_tracker.Poll(runtime, hk_bloom, overlay_open, suppress_input);
#if WUWA_INCLUDE_EOTF
    bool trig_eotf = false;
    if (EotfPausedForStandalone()) {
        g_hk_eotf_tracker.Sync(runtime, hk_eotf, overlay_open);
    } else {
        trig_eotf = g_hk_eotf_tracker.Poll(runtime, hk_eotf, overlay_open, suppress_input);
    }
#else
    constexpr bool trig_eotf = false;
#endif
    if (!trig_bloom && !trig_eotf)
        return;

    PendingSettingsSave save_job{};
    bool next_bloom = false;
#if WUWA_INCLUDE_EOTF
    bool next_eotf = false;
#endif
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        const AddonSettings prev_glare_cfg = g_cfg;
#if WUWA_INCLUDE_EOTF
        const EotfConfig prev_eotf_cfg = g_eotf_cfg;
#endif
        if (trig_bloom)
            g_cfg.enable_bloom = !g_cfg.enable_bloom;
        next_bloom = g_cfg.enable_bloom;
#if WUWA_INCLUDE_EOTF
        if (trig_eotf)
            g_eotf_cfg.enable_eotf_boost = !g_eotf_cfg.enable_eotf_boost;
        next_eotf = g_eotf_cfg.enable_eotf_boost;
        save_job = PrepareSaveSettingsLocked(runtime, prev_glare_cfg, prev_eotf_cfg);
#else
        save_job = PrepareSaveSettingsLocked(runtime, prev_glare_cfg);
#endif
    }
#if WUWA_INCLUDE_EOTF
    RecordEotfFlightEvent("Hotkey toggle: bloom=%d(trig=%d vk=%d) eotf=%d(trig=%d vk=%d) ov=%d",
                          next_bloom ? 1 : 0, trig_bloom ? 1 : 0, hk_bloom,
                          next_eotf ? 1 : 0, trig_eotf ? 1 : 0, hk_eotf,
                          overlay_open ? 1 : 0);
#else
    (void)next_bloom;
#endif
    DispatchPendingSettingsSave(runtime, std::move(save_job), /*coalesce_drag=*/false);
}

// ============================================================================
// Common DX12 Resource Helpers
// ============================================================================

void DestroyTex(device *dev, Tex2D &t) {
    ScopedAddonDispatch guard;
    if (!dev) { t = {}; return; }
    if (t.srv.handle) dev->destroy_resource_view(t.srv);
    if (t.uav.handle) dev->destroy_resource_view(t.uav);
    if (t.res.handle) dev->destroy_resource(t.res);
    t = {};
}

bool CreateTex(device *dev, uint32_t w, uint32_t h, format fmt, resource_usage usage,
               resource_usage initial_state, bool need_srv, bool need_uav, Tex2D &out,
               const char *dbg_name = nullptr) {
    ScopedAddonDispatch guard;
    DestroyTex(dev, out);
    if (!dev || w == 0 || h == 0) return false;

    resource_desc desc(w, h, 1, 1, fmt, 1, memory_heap::default_, usage);
    if (!dev->create_resource(desc, nullptr, initial_state, &out.res))
        return false;
    if (dbg_name)
        dev->set_resource_name(out.res, dbg_name);

    if (need_srv) {
        if (!dev->create_resource_view(out.res, resource_usage::shader_resource, resource_view_desc(fmt), &out.srv)) {
            DestroyTex(dev, out);
            return false;
        }
    }
    if (need_uav) {
        if (!dev->create_resource_view(out.res, resource_usage::unordered_access, resource_view_desc(fmt), &out.uav)) {
            DestroyTex(dev, out);
            return false;
        }
    }
    out.width = w;
    out.height = h;
    out.fmt = fmt;
    out.state = initial_state;
    return true;
}

void TransitionTex(command_list *cmd, Tex2D &t, resource_usage new_state) {
    if (t.state == new_state) return;
    EmitSafeBarrier(cmd, t.res, t.state, new_state);
    t.state = new_state;
}

void TransitionPair(command_list *cmd, resource r0, resource_usage o0, resource_usage n0,
                    resource r1, resource_usage o1, resource_usage n1) {
    EmitSafeBarrierPair(cmd, r0, o0, n0, r1, o1, n1);
}

bool CreateComputePipelineFromDxil(device *dev, pipeline_layout layout, const uint8_t *dxil, size_t dxil_size,
                                   const char *debug_name, pipeline &out_pipe) {
    if (out_pipe.handle) {
        dev->destroy_pipeline(out_pipe);
        out_pipe = { 0 };
    }
    shader_desc cs_desc = {};
    cs_desc.code = dxil;
    cs_desc.code_size = dxil_size;

    pipeline_subobject subobj = {};
    subobj.type = pipeline_subobject_type::compute_shader;
    subobj.count = 1;
    subobj.data = &cs_desc;

    if (!dev->create_pipeline(layout, 1, &subobj, &out_pipe)) {
        reshade::log::message(reshade::log::level::error,
            (std::string("WuWa_GlareBloom: create_pipeline failed for ") + debug_name).c_str());
        return false;
    }
    return true;
}

// ============================================================================
// Per-Queue Fences & Native-EOF Multi-Queue Deferred Retirement
// ============================================================================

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
    if (!dev || !queue || !IsD3D12Device(dev)) return nullptr;
    if (g_gpu.dev != nullptr && g_gpu.dev != dev) return nullptr;
    device *primary_dev = g_primary_device.load(std::memory_order_acquire);
    if (primary_dev != nullptr && primary_dev != dev) return nullptr;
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

#if WUWA_INCLUDE_EOTF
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

void UpdateAnyPostSubmitPendingLocked() {
    bool pending =
        g_gpu.last_writer_needs_post_signal ||
        (g_gpu.eotf_io.slot_valid[0] && g_gpu.eotf_io.slot_needs_post_signal[0]) ||
        (g_gpu.eotf_io.slot_valid[1] && g_gpu.eotf_io.slot_needs_post_signal[1]);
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
// calling ID3D12CommandQueue::Wait() across Streamline/FG queues (which causes AB-BA deadlocks).
void StampPendingPostSubmitFencesLocked(device *dev, uint64_t only_queue_token = 0) {
    if (!dev || !IsD3D12Device(dev))
        return;

    auto apply_stamped_token = [&](uint64_t tok, uint64_t new_val) {
        if (g_gpu.last_writer_needs_post_signal && g_gpu.last_writer_queue_token == tok) {
            g_gpu.last_writer_fence_val = new_val;
            g_gpu.last_writer_needs_post_signal = false;
        }
        for (int s = 0; s < 2; ++s) {
            if (g_gpu.eotf_io.slot_valid[s] && g_gpu.eotf_io.slot_needs_post_signal[s] &&
                g_gpu.eotf_io.slot_fence_token[s] == tok) {
                g_gpu.eotf_io.slot_fence_val[s] = new_val;
                g_gpu.eotf_io.slot_needs_post_signal[s] = false;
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
                g_gpu.last_writer_needs_post_signal = false;
            }
            for (int s = 0; s < 2; ++s) {
                if (g_gpu.eotf_io.slot_fence_token[s] == tok)
                    g_gpu.eotf_io.slot_needs_post_signal[s] = false;
            }
            for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
                if (g_gpu.ts_fence_token[s] == tok)
                    g_gpu.ts_needs_post_signal[s] = false;
            }
            return;
        }
        if (SignalQueueFenceNativeLocked(dev, *qf, /*allow_api_flush=*/false))
            apply_stamped_token(tok, qf->next_val);
    };

    if (g_gpu.last_writer_needs_post_signal)
        try_stamp_token(g_gpu.last_writer_queue_token);
    for (int s = 0; s < 2; ++s) {
        if (g_gpu.eotf_io.slot_valid[s] && g_gpu.eotf_io.slot_needs_post_signal[s])
            try_stamp_token(g_gpu.eotf_io.slot_fence_token[s]);
    }
    for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
        if (g_gpu.ts_in_flight[s] && g_gpu.ts_needs_post_signal[s])
            try_stamp_token(g_gpu.ts_fence_token[s]);
    }
    UpdateAnyPostSubmitPendingLocked();
}

// Non-blocking cross-queue ownership check for Present-queue immediate dispatches.
// Never emits target_queue->wait() across opaque FG middleware queues.
bool IsForeignWriterIdleForImmediateLocked(device *dev, command_queue *target_queue) {
    if (!dev || !target_queue || !IsD3D12Device(dev))
        return true;
    if (g_gpu.last_writer_queue_token == 0 || g_gpu.last_writer_fence_val == 0)
        return true;
    QueueFenceState *target_qf = GetOrCreateQueueFenceLocked(dev, target_queue);
    if (!target_qf || target_qf->token == g_gpu.last_writer_queue_token)
        return true;
    QueueFenceState *writer_qf = FindQueueFenceByTokenLocked(g_gpu.last_writer_queue_token);
    if (!writer_qf || !writer_qf->f.handle) {
        g_gpu.last_writer_queue_token = 0;
        g_gpu.last_writer_fence_val = 0;
        g_gpu.last_writer_needs_post_signal = false;
        UpdateAnyPostSubmitPendingLocked();
        return true;
    }
    if (g_gpu.last_writer_needs_post_signal) {
        StampPendingPostSubmitFencesLocked(dev, writer_qf->token);
        if (g_gpu.last_writer_needs_post_signal)
            return false;
    }
    if (dev->get_completed_fence_value(writer_qf->f) < g_gpu.last_writer_fence_val)
        return false;
    g_gpu.last_writer_queue_token = 0;
    g_gpu.last_writer_fence_val = 0;
    g_gpu.last_writer_needs_post_signal = false;
    UpdateAnyPostSubmitPendingLocked();
    return true;
}

// Non-blocking cross-queue ownership check for worker command-list recordings (Q_game).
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
        g_gpu.last_writer_needs_post_signal = false;
        UpdateAnyPostSubmitPendingLocked();
        return true;
    }
    if (g_gpu.last_writer_needs_post_signal) {
        StampPendingPostSubmitFencesLocked(dev, writer_qf->token);
        if (g_gpu.last_writer_needs_post_signal)
            return false;
    }
    if (dev->get_completed_fence_value(writer_qf->f) < g_gpu.last_writer_fence_val)
        return false;
    g_gpu.last_writer_queue_token = 0;
    g_gpu.last_writer_fence_val = 0;
    g_gpu.last_writer_needs_post_signal = false;
    UpdateAnyPostSubmitPendingLocked();
    return true;
}
#endif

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
#if WUWA_INCLUDE_EOTF
            if (it->second.token == g_gpu.last_writer_queue_token) {
                g_gpu.last_writer_queue_token = 0;
                g_gpu.last_writer_fence_val = 0;
                g_gpu.last_writer_needs_post_signal = false;
            }
            if (it->second.token == g_gpu.last_present_queue_token)
                g_gpu.last_present_queue_token = 0;
            if (it->second.token == g_gpu.last_worker_queue_token) {
                g_gpu.last_worker_queue_token = 0;
                g_gpu.last_eotf_worker_qkey.store(0, std::memory_order_release);
            }
            for (int s = 0; s < 2; ++s) {
                if (g_gpu.eotf_io.slot_fence_token[s] == it->second.token) {
                    g_gpu.eotf_io.slot_fence_token[s] = 0;
                    g_gpu.eotf_io.slot_fence_val[s] = 0;
                    g_gpu.eotf_io.slot_needs_post_signal[s] = false;
                }
                if (g_gpu.eotf_io.slot_reader_token[s] == it->second.token) {
                    g_gpu.eotf_io.slot_reader_token[s] = 0;
                    g_gpu.eotf_io.slot_reader_val[s] = 0;
                }
            }
            for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
                if (g_gpu.ts_fence_token[s] == it->second.token) {
                    g_gpu.ts_in_flight[s] = false;
                    g_gpu.ts_fence_token[s] = 0;
                    g_gpu.ts_fence_val[s] = 0;
                    g_gpu.ts_needs_post_signal[s] = false;
                }
            }
            UpdateAnyPostSubmitPendingLocked();
#endif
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
}

void RetireTexLocked(device *dev, Tex2D &t, bool defer = true) {
    if (!t.res.handle && !t.srv.handle && !t.uav.handle) {
        t = {};
        return;
    }
    if (defer && dev && IsD3D12Device(dev)) {
        RetiredGpuObject obj{};
        obj.res = t.res;
        obj.srv = t.srv;
        obj.uav = t.uav;
        obj.grace_native_eofs_left = 2;
        obj.retire_tp = std::chrono::steady_clock::now();
        obj.fences_stamped = false;
        g_gpu.retired_queue.push_back(std::move(obj));
        t = {};
        return;
    }
    DestroyTex(dev, t);
}

void RetireResourceViewLocked(device *dev, resource_view &v, bool defer = true) {
    if (!v.handle) return;
    if (defer && dev && IsD3D12Device(dev)) {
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
    if (dev && IsD3D12Device(dev))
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
    if (dev && present_queue)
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
    // generated 2x-6x FG Presents (or toggling EOTF off) can never drain grace before parallel
    // worker-thread command lists finish submitting to Q_game.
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

// ============================================================================
// Stage 2: 5-Mip Ocular Glare Compute Pipelines & Textures
// ============================================================================

void DestroyTargetSrvCacheLocked(device *dev, bool defer = true) {
    if (dev) {
        for (auto &kv : g_gpu.target_srv_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, defer);
        }
        for (auto &kv : g_gpu.target_uav_cache) {
            if (kv.second.handle)
                RetireResourceViewLocked(dev, kv.second, defer);
        }
    }
    g_gpu.target_srv_cache.clear();
    g_gpu.target_uav_cache.clear();
    g_gpu.RefreshTargetCacheFastLocked();
}

resource_view GetOrCreateTargetSrvLocked(device *dev, resource target_res, const resource_desc &tdesc, bool is_swapchain_bb) {
    if (!dev || !target_res.handle) return { 0 };
    if (is_swapchain_bb && !g_gpu.bb_supports_srv.load(std::memory_order_acquire))
        return { 0 };
    if ((tdesc.usage & resource_usage::shader_resource) == resource_usage::undefined)
        return { 0 };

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
    if (nf == format::r8g8b8a8_unorm_srgb || nf == format::b8g8r8a8_unorm_srgb)
        return { 0 }; // Avoid hardware sRGB linearization before manual shader sRGB decode
    resource_view srv{ 0 };
    if (!dev->create_resource_view(target_res, resource_usage::shader_resource, resource_view_desc(nf), &srv))
        return { 0 };
    g_gpu.target_srv_cache[target_res.handle] = srv;
    g_gpu.RefreshTargetCacheFastLocked();
    return srv;
}

resource_view GetOrCreateTargetUavLocked(device *dev, resource target_res, const resource_desc &tdesc, bool is_swapchain_bb) {
    if (!dev || !target_res.handle || !g_gpu.d3d12_typed_uav_load)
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

void DestroyIoPair(device *dev, IoTexPair &io, bool defer = true) {
    RetireTexLocked(dev, io.src, defer);
    RetireTexLocked(dev, io.out, defer);
    io.width = 0;
    io.height = 0;
    io.fmt = format::unknown;
}

void DestroyGlareResolutionTexturesLocked(device *dev, bool defer = true, bool clear_shared_view_cache = true) {
    if (clear_shared_view_cache)
        DestroyTargetSrvCacheLocked(dev, defer);
    DestroyIoPair(dev, g_gpu.io_cache[0], defer);
    DestroyIoPair(dev, g_gpu.io_cache[1], defer);
    for (int i = 0; i < kBloomMips; ++i)
        RetireTexLocked(dev, g_gpu.bloom_down[i], defer);
    for (int i = 0; i < kBloomMips - 1; ++i)
        RetireTexLocked(dev, g_gpu.bloom_up[i], defer);
    g_gpu.mip_width = 0;
    g_gpu.mip_height = 0;
    g_gpu.glare_idle_timer_armed = false;
}

void DestroyGlareGpuLocked(device *dev) {
    if (!dev) return;
    ScopedAddonDispatch guard;
    DestroyGlareResolutionTexturesLocked(dev, false);

    auto kill_pipe = [&](pipeline &p) { if (p.handle) { dev->destroy_pipeline(p); p = { 0 }; } };
    kill_pipe(g_gpu.cs_bloom_extract);
    kill_pipe(g_gpu.cs_bloom_extract_pq);
    kill_pipe(g_gpu.cs_bloom_extract_scrgb);
    kill_pipe(g_gpu.cs_bloom_down);
    kill_pipe(g_gpu.cs_bloom_up);
    kill_pipe(g_gpu.cs_composite);
    kill_pipe(g_gpu.cs_composite_pq);
    kill_pipe(g_gpu.cs_composite_scrgb);
    kill_pipe(g_gpu.cs_composite_inplace);
    kill_pipe(g_gpu.cs_composite_inplace_pq);
    kill_pipe(g_gpu.cs_composite_inplace_scrgb);

    if (g_gpu.linear_sampler.handle) { dev->destroy_sampler(g_gpu.linear_sampler); g_gpu.linear_sampler = { 0 }; }
    if (g_gpu.layout.handle) { dev->destroy_pipeline_layout(g_gpu.layout); g_gpu.layout = { 0 }; }

    g_gpu.initialized = false;
    g_gpu.init_failed = false;
    g_gpu.d3d12_typed_uav_load = false;
    g_gpu.bb_supports_srv.store(false, std::memory_order_release);
    g_gpu.bb_supports_uav.store(false, std::memory_order_release);
}

bool EnsureGlarePipelinesLocked(device *dev) {
    if (g_gpu.initialized) return true;
    if (g_gpu.init_failed) return false;

    constant_range c_range = {};
    c_range.binding = 0;
    c_range.dx_register_index = 0;
    c_range.dx_register_space = 0;
    c_range.count = static_cast<uint32_t>(sizeof(GlareCB) / sizeof(uint32_t));
    c_range.visibility = shader_stage::compute;

    descriptor_range srv_range = {};
    srv_range.binding = 0;
    srv_range.dx_register_index = 0;
    srv_range.dx_register_space = 0;
    srv_range.count = 3;
    srv_range.array_size = 1;
    srv_range.type = descriptor_type::texture_shader_resource_view;
    srv_range.visibility = shader_stage::compute;

    descriptor_range uav_range = {};
    uav_range.binding = 0;
    uav_range.dx_register_index = 0;
    uav_range.dx_register_space = 0;
    uav_range.count = 1;
    uav_range.array_size = 1;
    uav_range.type = descriptor_type::texture_unordered_access_view;
    uav_range.visibility = shader_stage::compute;

    descriptor_range smp_range = {};
    smp_range.binding = 0;
    smp_range.dx_register_index = 0;
    smp_range.dx_register_space = 0;
    smp_range.count = 1;
    smp_range.array_size = 1;
    smp_range.type = descriptor_type::sampler;
    smp_range.visibility = shader_stage::compute;

    pipeline_layout_param params[4] = {
        pipeline_layout_param(c_range),
        pipeline_layout_param(srv_range),
        pipeline_layout_param(uav_range),
        pipeline_layout_param(smp_range)
    };

    if (!dev->create_pipeline_layout(4, params, &g_gpu.layout)) {
        g_gpu.init_failed = true;
        g_gpu.status_msg = "Failed to create glow pipeline layout";
        return false;
    }

    sampler_desc sdesc = {};
    sdesc.filter = filter_mode::min_mag_mip_linear;
    sdesc.address_u = texture_address_mode::clamp;
    sdesc.address_v = texture_address_mode::clamp;
    sdesc.address_w = texture_address_mode::clamp;
    if (!dev->create_sampler(sdesc, &g_gpu.linear_sampler)) {
        DestroyGlareGpuLocked(dev);
        g_gpu.init_failed = true;
        g_gpu.status_msg = "Failed to create glow sampler";
        return false;
    }

    const bool ok =
        CreateComputePipelineFromDxil(dev, g_gpu.layout, wu_glare_dxil::kExtractBlob.dxil, wu_glare_dxil::kExtractBlob.dxil_size, "CS_BloomExtract", g_gpu.cs_bloom_extract) &&
        CreateComputePipelineFromDxil(dev, g_gpu.layout, wu_glare_dxil::kDownBlob.dxil,    wu_glare_dxil::kDownBlob.dxil_size,    "CS_BloomDownsample", g_gpu.cs_bloom_down) &&
        CreateComputePipelineFromDxil(dev, g_gpu.layout, wu_glare_dxil::kUpBlob.dxil,      wu_glare_dxil::kUpBlob.dxil_size,      "CS_BloomUpsample", g_gpu.cs_bloom_up) &&
        CreateComputePipelineFromDxil(dev, g_gpu.layout, wu_glare_dxil::kCompBlob.dxil,    wu_glare_dxil::kCompBlob.dxil_size,    "CS_Composite", g_gpu.cs_composite);

    if (!ok) {
        DestroyGlareGpuLocked(dev);
        g_gpu.init_failed = true;
        g_gpu.status_msg = "Glow shader init failed";
        return false;
    }

    auto try_glare_spec = [&](const wu_glare_dxil::ShaderBlob &blob, const char *name, pipeline &out_p) {
        if (!CreateComputePipelineFromDxil(dev, g_gpu.layout, blob.dxil, blob.dxil_size, name, out_p))
            out_p = { 0 };
    };
    try_glare_spec(wu_glare_dxil::kExtractPqBlob,    "CS_BloomExtract_PQ",    g_gpu.cs_bloom_extract_pq);
    try_glare_spec(wu_glare_dxil::kExtractScrgbBlob, "CS_BloomExtract_scRGB", g_gpu.cs_bloom_extract_scrgb);
    try_glare_spec(wu_glare_dxil::kCompPqBlob,       "CS_Composite_PQ",       g_gpu.cs_composite_pq);
    try_glare_spec(wu_glare_dxil::kCompScrgbBlob,    "CS_Composite_scRGB",    g_gpu.cs_composite_scrgb);

    g_gpu.dev = dev;
    g_gpu.d3d12_typed_uav_load = CheckD3D12TypedUavLoadSupport(dev);
    if (g_gpu.d3d12_typed_uav_load) {
        if (!CreateComputePipelineFromDxil(dev, g_gpu.layout,
                                           wu_glare_dxil::kCompInPlaceBlob.dxil,
                                           wu_glare_dxil::kCompInPlaceBlob.dxil_size,
                                           "CS_CompositeInPlace", g_gpu.cs_composite_inplace)) {
            g_gpu.cs_composite_inplace = { 0 };
        } else {
            try_glare_spec(wu_glare_dxil::kCompInPlacePqBlob,    "CS_CompositeInPlace_PQ",    g_gpu.cs_composite_inplace_pq);
            try_glare_spec(wu_glare_dxil::kCompInPlaceScrgbBlob, "CS_CompositeInPlace_scRGB", g_gpu.cs_composite_inplace_scrgb);
        }
    }
    g_gpu.initialized = true;
    g_gpu.status_msg = "Active";
    return true;
}

inline format NormalizeGlareIoFormat(format fmt) {
    const format nf = NormalizeColorViewFormat(fmt);
    if (nf == format::r8g8b8a8_unorm_srgb) return format::r8g8b8a8_unorm;
    if (nf == format::b8g8r8a8_unorm_srgb) return format::b8g8r8a8_unorm;
    return nf;
}

bool EnsureGlareResolutionTexturesLocked(command_queue *queue, device *dev, uint32_t w, uint32_t h, format target_fmt, IoTexPair *&out_io) {
    (void)queue;
    const format norm_fmt = NormalizeGlareIoFormat(target_fmt);
    const int slot = (norm_fmt == format::r16g16b16a16_float) ? 0 : 1;
    IoTexPair &io = g_gpu.io_cache[slot];

    if (g_gpu.mip_width != w || g_gpu.mip_height != h) {
        DestroyGlareResolutionTexturesLocked(dev, true);

        bool ok = true;
        for (int i = 0; i < kBloomMips && ok; ++i) {
            const uint32_t div = 1u << (i + 1);
            const uint32_t mw = (std::max)((w + div - 1u) / div, 1u);
            const uint32_t mh = (std::max)((h + div - 1u) / div, 1u);
            ok &= CreateTex(dev, mw, mh, format::r16g16b16a16_float,
                            resource_usage::shader_resource | resource_usage::unordered_access,
                            resource_usage::shader_resource, true, true, g_gpu.bloom_down[i], "WuWa_GlareDown");
            if (i < kBloomMips - 1) {
                ok &= CreateTex(dev, mw, mh, format::r16g16b16a16_float,
                                resource_usage::shader_resource | resource_usage::unordered_access,
                                resource_usage::shader_resource, true, true, g_gpu.bloom_up[i], "WuWa_GlareUp");
            }
        }
        if (!ok) {
            DestroyGlareResolutionTexturesLocked(dev, true);
            g_gpu.status_msg = "Failed to allocate glow textures";
            return false;
        }
        g_gpu.mip_width = w;
        g_gpu.mip_height = h;
    }

    if (io.width != w || io.height != h || io.fmt != norm_fmt) {
        DestroyIoPair(dev, io, true);

        bool ok = true;
        ok &= CreateTex(dev, w, h, norm_fmt,
                        resource_usage::shader_resource | resource_usage::copy_dest,
                        resource_usage::shader_resource, true, false, io.src, "WuWa_GlareSrc");
        ok &= CreateTex(dev, w, h, norm_fmt,
                        resource_usage::unordered_access | resource_usage::copy_source,
                        resource_usage::unordered_access, false, true, io.out, "WuWa_GlareOut");
        if (!ok) {
            DestroyIoPair(dev, io, true);
            g_gpu.status_msg = "Failed to allocate glow I/O textures";
            return false;
        }
        io.width = w;
        io.height = h;
        io.fmt = norm_fmt;
    }

    out_io = &io;
    return true;
}

void BindGlareSamplerOnce(command_list *cmd) {
    descriptor_table_update u_smp = {};
    u_smp.binding = 0;
    u_smp.count = 1;
    u_smp.type = descriptor_type::sampler;
    u_smp.descriptors = &g_gpu.linear_sampler;
    cmd->push_descriptors(shader_stage::compute, g_gpu.layout, 3, u_smp);
}

void ComputeUpsampleWeightsCpu(int level, float glare_blend, float ocular_psf_curve,
                               float &out_hi_weight, float &out_up_weight) {
    const float gm = std::clamp(glare_blend, 0.0f, 1.0f);
    const float h = 0.90f + (0.58f - 0.90f) * gm;
    const float u = 0.55f + (0.92f - 0.55f) * gm;
    const float wC0 = h;
    const float wC1 = u * h;
    const float wC2 = u * u * h;
    const float wC3 = u * u * u * h;
    const float wC4 = u * u * u * u;
    const float sumC = wC0 + wC1 + wC2 + wC3 + wC4;

    const float inv2ScSq = 1.0f / (2.0f * 0.065f * 0.065f);
    const float e1 = std::exp(-0.08f * 0.08f * inv2ScSq);
    const float e2 = std::exp(-0.16f * 0.16f * inv2ScSq);
    const float e3 = std::exp(-0.32f * 0.32f * inv2ScSq);
    const float c0 = (std::max)(1.0f - e1, 0.0f);
    const float c1 = (std::max)(e1 - e2, 0.0f);
    const float c2 = (std::max)(e2 - e3, 0.0f);
    const float c3 = (std::max)(e3, 0.0f);
    const float c4 = 0.0f;

    const float tvSq = 0.18f * 0.18f;
    const float q0 = 1.0f / std::sqrt(tvSq);
    const float q1 = 1.0f / std::sqrt(0.08f * 0.08f + tvSq);
    const float q2 = 1.0f / std::sqrt(0.16f * 0.16f + tvSq);
    const float q3 = 1.0f / std::sqrt(0.32f * 0.32f + tvSq);
    const float q4 = 1.0f / std::sqrt(0.64f * 0.64f + tvSq);
    const float q5 = 1.0f / std::sqrt(1.28f * 1.28f + tvSq);
    const float v0 = (std::max)(q0 - q1, 0.0f);
    const float v1 = (std::max)(q1 - q2, 0.0f);
    const float v2 = (std::max)(q2 - q3, 0.0f);
    const float v3 = (std::max)(q3 - q4, 0.0f);
    const float v4 = (std::max)(q4 - q5, 0.0f);
    const float invSumVeil = 1.0f / (std::max)(q0 - q5, 1e-6f);

    const float veilFrac = 0.12f + (0.72f - 0.12f) * gm;
    const float g0 = (c0 + (v0 * invSumVeil - c0) * veilFrac) * sumC;
    const float g1 = (c1 + (v1 * invSumVeil - c1) * veilFrac) * sumC;
    const float g2 = (c2 + (v2 * invSumVeil - c2) * veilFrac) * sumC;
    const float g3 = (c3 + (v3 * invSumVeil - c3) * veilFrac) * sumC;
    const float g4 = (c4 + (v4 * invSumVeil - c4) * veilFrac) * sumC;

    const float psfBlend = std::clamp(ocular_psf_curve, 0.0f, 1.0f);
    const float w0 = wC0 + (g0 - wC0) * psfBlend;
    const float w1 = wC1 + (g1 - wC1) * psfBlend;
    const float w2 = wC2 + (g2 - wC2) * psfBlend;
    const float w3 = wC3 + (g3 - wC3) * psfBlend;
    const float w4 = wC4 + (g4 - wC4) * psfBlend;

    const float r3w = (std::max)(w3 + w4, 1e-6f);
    const float s3 = (std::max)(h + u, 1e-6f);
    if (level == 3) {
        out_hi_weight = (w3 / r3w) * s3;
        out_up_weight = (w4 / r3w) * s3;
    } else if (level == 2) {
        out_hi_weight = w2;
        out_up_weight = r3w / s3;
    } else if (level == 1) {
        out_hi_weight = w1;
        out_up_weight = 1.0f;
    } else {
        out_hi_weight = w0;
        out_up_weight = 1.0f;
    }
}

float ComputeExtractSkipRawThreshCpu(int32_t cs_mode, float bloom_thresh, float soft_knee,
                                     float firefly_str, float paper_white) {
    const float scene_thresh = (std::max)(bloom_thresh, 1.0f);
    const float soft_floor = scene_thresh * (1.0f - std::clamp(soft_knee, 0.0f, 1.0f));
    const float ff_str = std::clamp(firefly_str, 0.0f, 1.0f);
    float safe_nits = soft_floor;
    if (ff_str > 0.001f) {
        const float ff_floor = (std::max)(scene_thresh, (std::max)(paper_white, 80.0f) * 0.85f) * (3.0f + (1.35f - 3.0f) * ff_str);
        const float ff_mult  = 4.0f + (1.5f - 4.0f) * ff_str;
        safe_nits = (std::min)(safe_nits, ff_floor / (std::max)(ff_mult, 1.0f));
    }
    safe_nits *= 0.995f;
    if (safe_nits <= 0.01f) return 0.0f;
    if (cs_mode == 1) {
        constexpr double m1 = 2610.0 / 16384.0;
        constexpr double m2 = 2523.0 / 32.0;
        constexpr double c1 = 3424.0 / 4096.0;
        constexpr double c2 = 2413.0 / 128.0;
        constexpr double c3 = 2392.0 / 128.0;
        const double y = std::pow(std::clamp(static_cast<double>(safe_nits) / 10000.0, 0.0, 1.0), m1);
        return static_cast<float>(std::pow((c1 + c2 * y) / (1.0 + c3 * y), m2));
    }
    if (cs_mode == 2)
        return safe_nits / 80.0f;
    return 0.0f;
}

void DispatchGlarePass(command_list *cmd, pipeline pipe, const GlareCB &params,
                       const resource_view *srvs, uint32_t srv_count,
                       resource_view uav, uint32_t dst_w, uint32_t dst_h,
                       uint32_t tg_x = 16u, uint32_t tg_y = 16u) {
    cmd->bind_pipeline(pipeline_stage::all_compute, pipe);
    cmd->push_constants(shader_stage::compute, g_gpu.layout, 0, 0, sizeof(GlareCB) / sizeof(uint32_t), &params);

    if (srv_count > 0) {
        descriptor_table_update u_srv = {};
        u_srv.binding = 0;
        u_srv.count = srv_count;
        u_srv.type = descriptor_type::texture_shader_resource_view;
        u_srv.descriptors = srvs;
        cmd->push_descriptors(shader_stage::compute, g_gpu.layout, 1, u_srv);
    }

    descriptor_table_update u_uav = {};
    u_uav.binding = 0;
    u_uav.count = 1;
    u_uav.type = descriptor_type::texture_unordered_access_view;
    u_uav.descriptors = &uav;
    cmd->push_descriptors(shader_stage::compute, g_gpu.layout, 2, u_uav);

    cmd->dispatch((dst_w + tg_x - 1u) / tg_x, (dst_h + tg_y - 1u) / tg_y, 1);
}

bool RunBloomOnTarget(command_list *cmd, command_queue *queue_for_wait, device *dev,
                      resource target_res, format target_fmt,
                      resource_usage target_state, bool is_pre_ui,
                      bool is_renodx_preui_intermediate = false) {
    if (!cmd || !IsD3D12Device(dev) || !BloomActive())
        return false;

    AddonSettings cfg;
    float eff_peak = fo32_runtime::kMonitorDefaultRollOffNits;
    float eff_pw = 203.0f;
    float eff_ui = 203.0f;
    float eff_thresh = 173.0f;
    bool found_renodx = false;
    int sc_gamma = 1;
    {
        std::lock_guard<std::mutex> clock(g_cfg_mutex);
        cfg = g_cfg;
        eff_peak = EffectivePeakNitsLocked();
        eff_pw = EffectivePaperWhiteNitsLocked();
        eff_ui = EffectiveUINitsLocked();
        eff_thresh = EffectiveBloomThresholdNitsLocked();
        found_renodx = g_found_renodx_keys;
        sc_gamma = EffectivePreUIGammaLocked();
    }
    if (!ComputeBloomActive(cfg))
        return false;

    const resource_desc tdesc = dev->get_resource_desc(target_res);
    if (tdesc.texture.width < 64 || tdesc.texture.height < 64 || tdesc.texture.samples > 1) return false;

    const format norm_fmt = NormalizeColorViewFormat(target_fmt != format::unknown ? target_fmt : tdesc.texture.format);

    const bool is_swapchain_bb = IsTrackedSwapchainBackbufferFast(target_res.handle);

    std::lock_guard<std::mutex> glock(g_gpu_mutex);

    if (!EnsureGlarePipelinesLocked(dev))
        return false;

    IoTexPair *io = nullptr;
    if (!EnsureGlareResolutionTexturesLocked(queue_for_wait, dev, tdesc.texture.width, tdesc.texture.height, norm_fmt, io))
        return false;

    const color_space bb_cs = ResolveSwapchainColorSpace();
    const format bb_fmt_cur = static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire));
    const bool bb_is_hdr = ComputeSwapchainIsHdr(bb_cs, bb_fmt_cur);
    const bool is_fp16 = (norm_fmt == format::r16g16b16a16_float);
    const bool is_hdr_fmt = IsSwapchainHdrFormat(norm_fmt);
    const bool has_renodx_preui = found_renodx || g_renodx_module_loaded.load(std::memory_order_relaxed);
    int32_t cs_mode = 1;
    if (is_renodx_preui_intermediate && is_fp16 && has_renodx_preui && bb_is_hdr) {
        cs_mode = 4;
    } else if (!is_hdr_fmt || !bb_is_hdr) {
        cs_mode = 3; // SDR BT.709 (engages non-negative BT.709 shoulder)
    } else if (bb_cs == color_space::hdr10_pq) {
        cs_mode = 1; // Explicit HDR10 PQ (including PQ-in-FP16 proxy)
    } else {
        cs_mode = is_fp16 ? 2 : 1;
    }

    // In SDR mode, ignore RenoDX HDR nit overrides (e.g. stale HDR INI presets) so SDR glow
    // automatically anchors to standard SDR white and scales cleanly with zero manual tweaks.
    if (cs_mode == 3) {
        eff_pw = cfg.paper_white_nits;
        eff_peak = eff_pw;
        eff_ui = eff_pw;
        eff_thresh = cfg.auto_scale_from_paper_white
            ? (std::max)(eff_pw * 0.85f, 1.0f)
            : (std::max)(cfg.bloom_threshold_nits, 1.0f);
    }

    GlareCB cb = {};
    cb.PeakNits = eff_peak;
    cb.PaperWhiteNits = eff_pw;
    cb.BloomThresholdNits = eff_thresh;
    cb.SoftKnee = cfg.soft_knee;
    cb.BloomIntensity = cfg.bloom_intensity;
    cb.GlareBlend = cfg.glare_blend;
    cb.GlareScatterRadius = cfg.glare_scatter_radius;
    cb.BloomSaturation = cfg.bloom_saturation;
    cb.UINits = eff_ui;
    cb.SwapChainGamma = sc_gamma;
    cb.PeakShoulderStart = cfg.peak_shoulder_start;
    cb.ColorSpaceMode = cs_mode;
    cb.FireflySuppression = cfg.firefly_suppression;
    cb.VFXEmissiveBleed = cfg.vfx_emissive_bleed;
    cb.OcularPSFCurve = cfg.ocular_psf_curve;
    cb.BaseWidth = g_gpu.mip_width;
    cb.ExtractSkipRawThresh = ComputeExtractSkipRawThreshCpu(cs_mode, eff_thresh, cfg.soft_knee, cfg.firefly_suppression, eff_pw);

    if (is_pre_ui && target_state == resource_usage::render_target)
        cmd->bind_render_targets_and_depth_stencil(0, nullptr, { 0 });

    const resource_view direct_srv = GetOrCreateTargetSrvLocked(dev, target_res, tdesc, is_swapchain_bb);
    const bool use_direct_srv = (direct_srv.handle != 0);
    const resource_view direct_uav = (use_direct_srv && g_gpu.cs_composite_inplace.handle != 0)
        ? GetOrCreateTargetUavLocked(dev, target_res, tdesc, is_swapchain_bb)
        : resource_view{ 0 };
    const bool use_inplace_comp = (direct_uav.handle != 0);

    resource_view active_src_srv = direct_srv;
    resource_usage target_cur_st = target_state;
    if (use_direct_srv) {
        if (target_state != resource_usage::shader_resource) {
            EmitSafeBarrier(cmd, target_res, target_state, resource_usage::shader_resource);
            target_cur_st = resource_usage::shader_resource;
        }
    } else {
        if (target_state == resource_usage::copy_source) {
            TransitionTex(cmd, io->src, resource_usage::copy_dest);
        } else {
            TransitionPair(cmd, target_res, target_state, resource_usage::copy_source,
                           io->src.res, io->src.state, resource_usage::copy_dest);
            io->src.state = resource_usage::copy_dest;
        }
        cmd->copy_resource(target_res, io->src.res);
        TransitionTex(cmd, io->src, resource_usage::shader_resource);
        active_src_srv = io->src.srv;
        target_cur_st = resource_usage::copy_source;
    }

    BindGlareSamplerOnce(cmd);

    TransitionTex(cmd, g_gpu.bloom_down[0], resource_usage::unordered_access);
    cb.SrcWidth = g_gpu.mip_width;
    cb.SrcHeight = g_gpu.mip_height;
    cb.DstWidth = g_gpu.bloom_down[0].width;
    cb.DstHeight = g_gpu.bloom_down[0].height;
    resource_view srvs_be[1] = { active_src_srv };
    pipeline extract_pipe = g_gpu.cs_bloom_extract;
    if (cb.ColorSpaceMode == 1 && g_gpu.cs_bloom_extract_pq.handle)
        extract_pipe = g_gpu.cs_bloom_extract_pq;
    else if (cb.ColorSpaceMode == 2 && g_gpu.cs_bloom_extract_scrgb.handle)
        extract_pipe = g_gpu.cs_bloom_extract_scrgb;
    DispatchGlarePass(cmd, extract_pipe, cb, srvs_be, 1, g_gpu.bloom_down[0].uav, cb.DstWidth, cb.DstHeight, 16u, 16u);

    for (int i = 1; i < kBloomMips; ++i) {
        TransitionPair(cmd,
                       g_gpu.bloom_down[i - 1].res, g_gpu.bloom_down[i - 1].state, resource_usage::shader_resource,
                       g_gpu.bloom_down[i].res,     g_gpu.bloom_down[i].state,     resource_usage::unordered_access);
        g_gpu.bloom_down[i - 1].state = resource_usage::shader_resource;
        g_gpu.bloom_down[i].state     = resource_usage::unordered_access;
        cb.SrcWidth = g_gpu.bloom_down[i - 1].width;
        cb.SrcHeight = g_gpu.bloom_down[i - 1].height;
        cb.DstWidth = g_gpu.bloom_down[i].width;
        cb.DstHeight = g_gpu.bloom_down[i].height;
        resource_view srvs_bd[1] = { g_gpu.bloom_down[i - 1].srv };
        DispatchGlarePass(cmd, g_gpu.cs_bloom_down, cb, srvs_bd, 1, g_gpu.bloom_down[i].uav, cb.DstWidth, cb.DstHeight, 16u, 16u);
    }

    for (int i = kBloomMips - 2; i >= 0; --i) {
        Tex2D &low_tex = (i == kBloomMips - 2) ? g_gpu.bloom_down[i + 1] : g_gpu.bloom_up[i + 1];
        TransitionPair(cmd,
                       low_tex.res,          low_tex.state,          resource_usage::shader_resource,
                       g_gpu.bloom_up[i].res, g_gpu.bloom_up[i].state, resource_usage::unordered_access);
        low_tex.state          = resource_usage::shader_resource;
        g_gpu.bloom_up[i].state = resource_usage::unordered_access;

        cb.SrcWidth = low_tex.width;
        cb.SrcHeight = low_tex.height;
        cb.DstWidth = g_gpu.bloom_up[i].width;
        cb.DstHeight = g_gpu.bloom_up[i].height;
        cb.UpsampleLevel = i;
        ComputeUpsampleWeightsCpu(i, cfg.glare_blend, cfg.ocular_psf_curve, cb.UpsampleHiWeight, cb.UpsampleUpWeight);
        resource_view srvs_bu[2] = { low_tex.srv, g_gpu.bloom_down[i].srv };
        DispatchGlarePass(cmd, g_gpu.cs_bloom_up, cb, srvs_bu, 2, g_gpu.bloom_up[i].uav, cb.DstWidth, cb.DstHeight, 16u, 16u);
    }

    cb.SrcWidth = g_gpu.mip_width;
    cb.SrcHeight = g_gpu.mip_height;
    cb.DstWidth = g_gpu.mip_width;
    cb.DstHeight = g_gpu.mip_height;
    if (use_inplace_comp) {
        TransitionPair(cmd,
                       g_gpu.bloom_up[0].res, g_gpu.bloom_up[0].state, resource_usage::shader_resource,
                       target_res,            target_cur_st,           resource_usage::unordered_access);
        g_gpu.bloom_up[0].state = resource_usage::shader_resource;
        resource_view srvs_ip[2] = { g_gpu.bloom_up[0].srv, g_gpu.bloom_up[kBloomMips - 2].srv };
        pipeline comp_ip_pipe = g_gpu.cs_composite_inplace;
        if (cb.ColorSpaceMode == 1 && g_gpu.cs_composite_inplace_pq.handle)
            comp_ip_pipe = g_gpu.cs_composite_inplace_pq;
        else if (cb.ColorSpaceMode == 2 && g_gpu.cs_composite_inplace_scrgb.handle)
            comp_ip_pipe = g_gpu.cs_composite_inplace_scrgb;
        DispatchGlarePass(cmd, comp_ip_pipe, cb, srvs_ip, 2, direct_uav, cb.DstWidth, cb.DstHeight, 16u, 8u);
        if (target_state != resource_usage::unordered_access)
            EmitSafeBarrier(cmd, target_res, resource_usage::unordered_access, target_state);
    } else {
        TransitionPair(cmd,
                       g_gpu.bloom_up[0].res, g_gpu.bloom_up[0].state, resource_usage::shader_resource,
                       io->out.res,           io->out.state,           resource_usage::unordered_access);
        g_gpu.bloom_up[0].state = resource_usage::shader_resource;
        io->out.state           = resource_usage::unordered_access;
        resource_view srvs_comp[3] = { active_src_srv, g_gpu.bloom_up[0].srv, g_gpu.bloom_up[kBloomMips - 2].srv };
        pipeline comp_pipe = g_gpu.cs_composite;
        if (cb.ColorSpaceMode == 1 && g_gpu.cs_composite_pq.handle)
            comp_pipe = g_gpu.cs_composite_pq;
        else if (cb.ColorSpaceMode == 2 && g_gpu.cs_composite_scrgb.handle)
            comp_pipe = g_gpu.cs_composite_scrgb;
        DispatchGlarePass(cmd, comp_pipe, cb, srvs_comp, 3, io->out.uav, cb.DstWidth, cb.DstHeight, 16u, 8u);

        TransitionPair(cmd, io->out.res, resource_usage::unordered_access, resource_usage::copy_source,
                       target_res, target_cur_st, resource_usage::copy_dest);
        cmd->copy_resource(io->out.res, target_res);
        TransitionPair(cmd, io->out.res, resource_usage::copy_source, resource_usage::unordered_access,
                       target_res, resource_usage::copy_dest, target_state);
        io->out.state = resource_usage::unordered_access;
    }
    return true;
}

// ============================================================================
// Stage 3 (WUWA_INCLUDE_EOTF): Pre-FG Proxy Detector, EOTF Pipeline & Screenshot Ring
// ============================================================================

#if WUWA_INCLUDE_EOTF

std::shared_mutex g_res_mutex;
struct FullResInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    format   fmt = format::unknown;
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

using fo32_prefg::CandidateScore;
using fo32_prefg::DerivedReplayTarget;
using fo32_prefg::HudlessLeafDiag;
using fo32_prefg::HudlessReplayStats;
using fo32_prefg::IsFullSubresourceCopy;
using fo32_prefg::ProxyDetectorState;

ProxyDetectorState g_det;
std::atomic<uint64_t> g_diag_log_until_ms{ 0 };

uint64_t GetEotfSteadyNowMs() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_gpu.eotf_start_time).count();
    return static_cast<uint64_t>(ms < 0 ? 0 : ms) + 1ull;
}

struct EotfFlightEvent {
    uint64_t steady_ms = 0;
    char     text[184] = {};
};
constexpr size_t kEotfFlightCap = 32u;
std::mutex      g_flight_mutex;
EotfFlightEvent g_flight_ring[kEotfFlightCap]{};
uint64_t        g_flight_seq = 0;
std::atomic<int>      g_flight_last_bh_mode{ -1 }; // 0=3D, 1=2DMenu, 2=VideoPostUI, 3=StdCatchup, 4=FP16PreUI
std::atomic<uint64_t> g_flight_last_split_ms{ 0 };

void RecordEotfFlightEvent(const char *fmt, ...) {
    EotfFlightEvent ev{};
    ev.steady_ms = GetEotfSteadyNowMs();
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(ev.text, sizeof(ev.text), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(g_flight_mutex);
    g_flight_ring[g_flight_seq % kEotfFlightCap] = ev;
    g_flight_seq++;
}

void NoteBeforeHudFlightMode(int new_mode, const char *detail) {
    const int prev = g_flight_last_bh_mode.load(std::memory_order_relaxed);
    if (prev == new_mode) return;
    if (g_flight_last_bh_mode.exchange(new_mode, std::memory_order_acq_rel) == new_mode) return;
    static constexpr const char *kModeNames[5] = { "3D_PreUI", "2D_Menu", "Video_PostUI", "Std_Catchup", "FP16_PreUI" };
    const char *p_str = (prev >= 0 && prev < 5) ? kModeNames[prev] : "Init";
    const char *n_str = (new_mode >= 0 && new_mode < 5) ? kModeNames[new_mode] : "Unknown";
    RecordEotfFlightEvent("Before-HUD mode %s -> %s (%s)", p_str, n_str, detail ? detail : "");
}

void SetBloomHookPath(int path_id) {
    g_hook_path_id.store(path_id, std::memory_order_relaxed);
    const int prev = g_flight_last_hook_path.load(std::memory_order_relaxed);
    if (prev == path_id) return;
    if (g_flight_last_hook_path.exchange(path_id, std::memory_order_acq_rel) == path_id) return;
    static constexpr const char *kPathNames[8] = {
        "Waiting", "PostTonemap", "PreUI_UIHash", "PreUI_Blend",
        "PresentFallback", "Skipped_2DOrVideo", "PreUI_Ring", "PreFG_1x"
    };
    const char *p_str = (prev >= 0 && prev < 8) ? kPathNames[prev] : "Init";
    const char *n_str = (path_id >= 0 && path_id < 8) ? kPathNames[path_id] : "Unknown";
    RecordEotfFlightEvent("Bloom hook_path %s -> %s", p_str, n_str);
}

void DumpEotfFlightRecorder() {
    EotfFlightEvent snap[kEotfFlightCap]{};
    size_t count = 0;
    const uint64_t now_ms = GetEotfSteadyNowMs();
    {
        std::lock_guard<std::mutex> lock(g_flight_mutex);
        const uint64_t total = g_flight_seq;
        count = static_cast<size_t>((std::min)(total, static_cast<uint64_t>(kEotfFlightCap)));
        const uint64_t start = total - count;
        for (size_t i = 0; i < count; ++i)
            snap[i] = g_flight_ring[(start + i) % kEotfFlightCap];
    }
    bool bloom_en = false, strict3d = true, eotf_en = false;
    int timing = 0, hk_bloom = 0, hk_eotf = 0;
    {
        std::lock_guard<std::mutex> clock(g_cfg_mutex);
        bloom_en = g_cfg.enable_bloom;
        strict3d = g_cfg.strict_3d_only;
        hk_bloom = g_cfg.hotkey_bloom;
        eotf_en  = g_eotf_cfg.enable_eotf_boost;
        timing   = g_eotf_cfg.hook_timing;
        hk_eotf  = g_eotf_cfg.hotkey_eotf;
    }
    char msg[288] = {};
    std::snprintf(msg, sizeof(msg),
        "WuWa_GlareBloom_EOTF [flight]: Live state: bloom=%d(active=%d) strict3d=%d eotf=%d(active=%d) timing=%d hook_path=%d hk_bloom=%d hk_eotf=%d vid=%d(over3d=%d) ring_locked=%d ring_owns_preui=%d",
        bloom_en ? 1 : 0, BloomActive() ? 1 : 0, strict3d ? 1 : 0,
        eotf_en ? 1 : 0, EotfActive() ? 1 : 0, timing,
        g_hook_path_id.load(std::memory_order_relaxed), hk_bloom, hk_eotf,
        g_video_mode_latched.load(std::memory_order_acquire) ? 1 : 0,
        g_video_over_3d_active.load(std::memory_order_acquire) ? 1 : 0,
        g_det.has_locked_ring.load(std::memory_order_acquire) ? 1 : 0,
        g_det.ring_owns_preui_eotf.load(std::memory_order_acquire) ? 1 : 0);
    reshade::log::message(reshade::log::level::info, msg);
    std::snprintf(msg, sizeof(msg),
        "WuWa_GlareBloom_EOTF [flight]: Dumping %zu recent transition event(s) prior to capture:", count);
    reshade::log::message(reshade::log::level::info, msg);
    for (size_t i = 0; i < count; ++i) {
        const double age_s = (now_ms >= snap[i].steady_ms)
            ? static_cast<double>(now_ms - snap[i].steady_ms) * 0.001
            : 0.0;
        std::snprintf(msg, sizeof(msg),
            "WuWa_GlareBloom_EOTF [flight]:   [T-%.2fs] %s", age_s, snap[i].text);
        reshade::log::message(reshade::log::level::info, msg);
    }
}

bool IsEotfDiagLogActive() {
    const uint64_t until_ms = g_diag_log_until_ms.load(std::memory_order_relaxed);
    if (until_ms == 0) return false;
    if (GetEotfSteadyNowMs() <= until_ms) return true;
    g_diag_log_until_ms.store(0, std::memory_order_relaxed);
    return false;
}

inline bool IsPureFullscreenVideoActive() {
    return g_video_mode_latched.load(std::memory_order_acquire) &&
           !g_video_over_3d_active.load(std::memory_order_acquire);
}

inline void AdvanceVideoPlaybackFrameCounter() {
    const bool saw_vid = g_saw_video_decode_this_frame.exchange(false, std::memory_order_acq_rel);
    const bool saw_3d  = g_saw_3d_output_this_frame.exchange(false, std::memory_order_acq_rel);
    const uint64_t now_ms = GetEotfSteadyNowMs();
    if (saw_vid) {
        g_video_mode_latched.store(true, std::memory_order_release);
        g_video_frames_since_decode.store(0, std::memory_order_relaxed);
        if (saw_3d) {
            g_video_over_3d_active.store(true, std::memory_order_release);
            g_video_pure_frames.store(0, std::memory_order_relaxed);
        } else {
            const uint32_t pure = g_video_pure_frames.fetch_add(1, std::memory_order_acq_rel) + 1u;
            if (pure >= 2u)
                g_video_over_3d_active.store(false, std::memory_order_release);
        }
    } else if (g_video_mode_latched.load(std::memory_order_acquire)) {
        const uint32_t idle = g_video_frames_since_decode.fetch_add(1, std::memory_order_acq_rel) + 1u;
        const uint64_t last_vid_ms = g_last_video_decode_ms.load(std::memory_order_acquire);
        const uint64_t elapsed_ms = (last_vid_ms != 0 && now_ms >= last_vid_ms) ? (now_ms - last_vid_ms) : 0ull;
        bool over_3d = g_video_over_3d_active.load(std::memory_order_acquire);
        if (saw_3d) {
            g_video_pure_frames.store(0, std::memory_order_relaxed);
        } else if (over_3d) {
            // Direct transition from live 3D with an in-world TV/UMG MediaTexture into a 24/30 FPS
            // pure fullscreen cutscene: count non-3D native frames even between sparse video decodes
            // so pure fullscreen cutscenes promote to Post-UI boost within <= 2 native frames.
            const uint32_t pure = g_video_pure_frames.fetch_add(1, std::memory_order_acq_rel) + 1u;
            if (pure >= 2u) {
                g_video_over_3d_active.store(false, std::memory_order_release);
                over_3d = false;
            }
        }
        bool should_clear = false;
        if (saw_3d && !over_3d) {
            // Confirmed pure non-3D cutscene ended and 3D gameplay resumed -> instant 0-delay return.
            should_clear = true;
        } else if (saw_3d && over_3d) {
            // In-world/UMG MediaPlayer video over live 3D: framerate-independent real-time hysteresis
            // keeps over_3d latched across sparse 15-30 FPS decode gaps without strobing, with a
            // 24-native-frame ceiling for deterministic clearance on high-FPS / offline runs.
            should_clear = (idle >= kVideoOver3dMinIdleNativeFrames && elapsed_ms >= kVideoOver3dGraceMs) ||
                           (idle >= kVideoDecodeMaxIdleNativeFrames);
        } else {
            should_clear = (idle >= kVideoDecodeMaxIdleNativeFrames);
        }
        if (should_clear) {
            g_video_mode_latched.store(false, std::memory_order_release);
            g_video_over_3d_active.store(false, std::memory_order_release);
            g_video_pure_frames.store(0, std::memory_order_relaxed);
            g_video_frames_since_decode.store(0, std::memory_order_relaxed);
            RecordEotfFlightEvent("Video latch OFF (saw3d=%d over3d=%d idle=%u elapsed=%llums)",
                saw_3d ? 1 : 0, over_3d ? 1 : 0, idle, static_cast<unsigned long long>(elapsed_ms));
            if (IsEotfDiagLogActive()) {
                char msg[192] = {};
                std::snprintf(msg, sizeof(msg),
                    "WuWa_GlareBloom_EOTF [diag]: Video latch OFF (saw3d=%d over3d=%d idle=%u elapsed=%llums)",
                    saw_3d ? 1 : 0, over_3d ? 1 : 0, idle, static_cast<unsigned long long>(elapsed_ms));
                reshade::log::message(reshade::log::level::info, msg);
            }
        }
    }
}

struct PreUiFrameTag {
    uint64_t scene_res = 0;
    bool     is_clean  = false;
};
constexpr size_t kMaxPreUiFrameTags = 8u;

fo32_runtime::DeferredScreenshotController g_shot_ctrl;
std::mutex                   g_preui_shot_mutex;
std::deque<PreUiFrameTag>    g_preui_frame_tags;
std::unordered_set<uint64_t> g_preui_clean_shot_bbs;
std::unordered_set<uint64_t> g_preui_boosted_bbs;
std::atomic<bool>            g_preui_clean_exec_ready{ false };
std::atomic<bool>            g_has_preui_shot_state{ false };

void OnSuppressScreenshotOverlay(effect_runtime *runtime);

void ResetPreUiShotTracking() {
    g_preui_clean_exec_ready.store(false, std::memory_order_release);
    g_has_preui_shot_state.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_preui_shot_mutex);
    g_preui_frame_tags.clear();
    g_preui_clean_shot_bbs.clear();
    g_preui_boosted_bbs.clear();
}

void ResetEotfCycleOnSettingTransition(bool prev_active, bool new_active, int prev_timing, int new_timing) {
    const bool timing_changed = (prev_timing != new_timing);
    const bool ring_to_ring_switch =
        prev_active && new_active &&
        g_det.has_locked_ring.load(std::memory_order_acquire) &&
        ((prev_timing == 0 && new_timing == 2) || (prev_timing == 2 && new_timing == 0));
    if (!ring_to_ring_switch) {
        bool evicted_shot = false;
        {
            std::lock_guard<std::mutex> dlock(g_det.mutex);
            g_det.ResetActiveCycleKeepRingLocked(GetEotfSteadyNowMs(),
                                                 /*allow_unlocked_immediate_fallback=*/(new_timing == 0));
            evicted_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
        }
        if (evicted_shot)
            g_shot_ctrl.ReleaseCleanSlotClaim();
    }
    g_ran_pre_ui_eotf_this_frame.store(false, std::memory_order_release);
    g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
    g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
    g_need_postui_hud_measure.store(false, std::memory_order_release);
    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
        g_hud_apl_clear_pending.store(true, std::memory_order_release);
    if (timing_changed) {
        g_gpu.running_prefg.store(false, std::memory_order_release);
        g_gpu.running_preui_eotf.store(false, std::memory_order_release);
        ResetPreUiShotTracking();
    }
}

void PushPreUiFrameTag(uint64_t scene_res, bool is_clean) {
    std::lock_guard<std::mutex> lock(g_preui_shot_mutex);
    while (g_preui_frame_tags.size() >= kMaxPreUiFrameTags)
        g_preui_frame_tags.pop_front();
    g_preui_frame_tags.push_back(PreUiFrameTag{ scene_res, is_clean });
    g_has_preui_shot_state.store(true, std::memory_order_release);
}

void RecordPreUiBoundSwapchainBackbuffer(CmdTrack *tr, uint64_t res_handle) {
    if (!res_handle || !EotfPreUIActive() || g_det.ring_owns_preui_eotf.load(std::memory_order_acquire))
        return;
    if (tr && tr->preui_bound_bb == res_handle)
        return;
    bool is_bb = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        is_bb = (g_swapchain_backbuffers.find(res_handle) != g_swapchain_backbuffers.end());
    }
    if (!is_bb) return;

    std::lock_guard<std::mutex> lock(g_preui_shot_mutex);
    // Preserve classification if another CL in the same frame binds this unpresented BB again.
    if (g_preui_clean_shot_bbs.find(res_handle) != g_preui_clean_shot_bbs.end()) {
        if (tr) {
            tr->preui_bound_bb = res_handle;
            tr->preui_wrote_clean_bb = true;
        }
        return;
    }
    if (g_preui_boosted_bbs.find(res_handle) != g_preui_boosted_bbs.end()) {
        if (tr) {
            tr->preui_bound_bb = res_handle;
            tr->preui_wrote_clean_bb = false;
        }
        return;
    }
    if (g_preui_frame_tags.empty())
        return;
    const PreUiFrameTag tag = g_preui_frame_tags.front();
    g_preui_frame_tags.pop_front();
    if (tr) {
        tr->preui_bound_bb = res_handle;
        tr->preui_wrote_clean_bb = tag.is_clean;
    }
    if (tag.is_clean) {
        g_preui_clean_shot_bbs.insert(res_handle);
        g_preui_boosted_bbs.erase(res_handle);
    } else {
        g_preui_boosted_bbs.insert(res_handle);
        g_preui_clean_shot_bbs.erase(res_handle);
    }
    g_has_preui_shot_state.store(true, std::memory_order_release);
}

bool IsOwnInternalTextureHandleLocked(uint64_t h) {
    if (!h) return false;
    for (int s = 0; s < 2; ++s) {
        if (h == g_gpu.io_cache[s].src.res.handle || h == g_gpu.io_cache[s].out.res.handle)
            return true;
    }
    for (int i = 0; i < kBloomMips; ++i) {
        if (h == g_gpu.bloom_down[i].res.handle) return true;
        if (i < kBloomMips - 1 && h == g_gpu.bloom_up[i].res.handle) return true;
    }
    if (h == g_gpu.eotf_io.src[0].res.handle ||
        h == g_gpu.eotf_io.src[1].res.handle ||
        h == g_gpu.eotf_io.out_boost.res.handle ||
        h == g_gpu.eotf_io.shot_backup.res.handle ||
        h == g_gpu.eotf_io.inv_src.res.handle ||
        h == g_gpu.eotf_io.inv_out.res.handle ||
        h == g_gpu.hud_measure_copy.res.handle ||
        h == g_gpu.ts_readback.handle ||
        h == g_gpu.tex_row_hist_count.res.handle ||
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
        h == g_gpu.tex_neural_state.res.handle ||
        h == g_gpu.tex_hud_apl.res.handle)
        return true;
    for (const auto &r : g_gpu.retired_queue) {
        if (r.res.handle == h)
            return true;
    }
    return false;
}

void DestroyEotfStage(device *dev, EotfStageGpu &st) {
    if (!dev) { st = {}; return; }
    if (st.pipe.handle) { dev->destroy_pipeline(st.pipe); st.pipe = { 0 }; }
    if (st.layout.handle) { dev->destroy_pipeline_layout(st.layout); st.layout = { 0 }; }
}

bool CreateEotfStage(device *dev, uint32_t srv_count, uint32_t uav_count, const fo32_eotf_dxil::ShaderBlob &blob,
                     const char *name, EotfStageGpu &out_st) {
    DestroyEotfStage(dev, out_st);

    constant_range c_range = {};
    c_range.binding = 0;
    c_range.dx_register_index = 0;
    c_range.dx_register_space = 0;
    c_range.count = static_cast<uint32_t>(sizeof(EotfAddonCB) / sizeof(uint32_t));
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
            (std::string("WuWa_GlareBloom_EOTF: create_pipeline_layout failed for ") + name).c_str());
        return false;
    }

    if (!CreateComputePipelineFromDxil(dev, out_st.layout, blob.dxil, blob.dxil_size, name, out_st.pipe)) {
        DestroyEotfStage(dev, out_st);
        return false;
    }
    return true;
}

void DestroyEotfResolutionTexturesLocked(device *dev, bool defer = true, bool clear_shared_view_cache = true) {
    if (clear_shared_view_cache)
        DestroyTargetSrvCacheLocked(dev, defer);
    RetireTexLocked(dev, g_gpu.eotf_io.src[0], defer);
    RetireTexLocked(dev, g_gpu.eotf_io.src[1], defer);
    RetireTexLocked(dev, g_gpu.eotf_io.out_boost, defer);
    RetireTexLocked(dev, g_gpu.eotf_io.shot_backup, defer);
    RetireTexLocked(dev, g_gpu.eotf_io.inv_src, defer);
    RetireTexLocked(dev, g_gpu.eotf_io.inv_out, defer);
    RetireTexLocked(dev, g_gpu.hud_measure_copy, defer);
    g_gpu.eotf_io.width = 0;
    g_gpu.eotf_io.height = 0;
    g_gpu.eotf_io.fmt = format::unknown;
    g_gpu.eotf_io.last_captured_slot = -1;
    g_gpu.eotf_io.next_capture_slot = 0;
    g_gpu.eotf_io.slot_fence_token[0] = 0;
    g_gpu.eotf_io.slot_fence_token[1] = 0;
    g_gpu.eotf_io.slot_fence_val[0] = 0;
    g_gpu.eotf_io.slot_fence_val[1] = 0;
    g_gpu.eotf_io.slot_needs_post_signal[0] = false;
    g_gpu.eotf_io.slot_needs_post_signal[1] = false;
    g_gpu.eotf_io.slot_reader_token[0] = 0;
    g_gpu.eotf_io.slot_reader_token[1] = 0;
    g_gpu.eotf_io.slot_reader_val[0] = 0;
    g_gpu.eotf_io.slot_reader_val[1] = 0;
    g_gpu.eotf_io.slot_valid[0] = false;
    g_gpu.eotf_io.slot_valid[1] = false;
    UpdateAnyPostSubmitPendingLocked();

    RetireTexLocked(dev, g_gpu.tex_row_hist_count, defer);
    RetireTexLocked(dev, g_gpu.tex_row_hist_offset10, defer);
    RetireTexLocked(dev, g_gpu.tex_row_hist_max_nits, defer);
    RetireTexLocked(dev, g_gpu.tex_row_meta, defer);
    RetireTexLocked(dev, g_gpu.tex_hlpq_a, defer);
    RetireTexLocked(dev, g_gpu.tex_hlpq_b, defer);
    g_gpu.eotf_res_w = 0;
    g_gpu.eotf_res_h = 0;
    g_gpu.eotf_idle_timer_armed = false;
}

void DestroyEotfPersistentTexturesLocked(device *dev) {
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
    DestroyTex(dev, g_gpu.tex_hud_apl);
    g_gpu.eotf_persistent_ready = false;
    g_gpu.last_applied_eotf_settings_gen = 0;
}

void DestroyEotfGpuLocked(device *dev) {
    if (!dev) return;
    ScopedAddonDispatch guard;
    DestroyEotfResolutionTexturesLocked(dev, false);
    DestroyEotfPersistentTexturesLocked(dev);

    if (g_gpu.ts_readback.handle) { dev->destroy_resource(g_gpu.ts_readback); g_gpu.ts_readback = { 0 }; }
    if (g_gpu.ts_heap.handle)     { dev->destroy_query_heap(g_gpu.ts_heap);   g_gpu.ts_heap = { 0 }; }
    std::memset(g_gpu.ts_fence_token, 0, sizeof(g_gpu.ts_fence_token));
    std::memset(g_gpu.ts_fence_val, 0, sizeof(g_gpu.ts_fence_val));
    std::memset(g_gpu.ts_in_flight, 0, sizeof(g_gpu.ts_in_flight));
    std::memset(g_gpu.ts_needs_post_signal, 0, sizeof(g_gpu.ts_needs_post_signal));
    g_gpu.ts_next_slot = 0;
    g_gpu.last_imm_src_slot = -1;
    g_gpu.last_imm_ts_slot = -1;
    g_gpu.last_applied_eotf_settings_gen = 0;

    g_gpu.bb_supports_srv.store(false, std::memory_order_release);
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

    DestroyEotfStage(dev, g_gpu.st_setup);
    DestroyEotfStage(dev, g_gpu.st_build);
    DestroyEotfStage(dev, g_gpu.st_solve);
    DestroyEotfStage(dev, g_gpu.st_hl_h);
    DestroyEotfStage(dev, g_gpu.st_hl_v);
    DestroyEotfStage(dev, g_gpu.st_main);
    DestroyEotfStage(dev, g_gpu.st_main_inplace);
    DestroyEotfStage(dev, g_gpu.st_inv_shot);
    DestroyEotfStage(dev, g_gpu.st_hud_apl);

    if (g_gpu.smp_point.handle)  { dev->destroy_sampler(g_gpu.smp_point);  g_gpu.smp_point = { 0 }; }
    if (g_gpu.smp_linear.handle) { dev->destroy_sampler(g_gpu.smp_linear); g_gpu.smp_linear = { 0 }; }

    g_gpu.eotf_initialized = false;
    g_gpu.eotf_init_failed = false;
    g_gpu.last_writer_queue_token = 0;
    g_gpu.last_writer_fence_val = 0;
    g_gpu.last_writer_needs_post_signal = false;
    g_gpu.pending_post_signal_arm_seq = 0;
    g_gpu.last_present_queue_token = 0;
    g_gpu.last_worker_queue_token = 0;
    g_gpu.last_eotf_worker_qkey.store(0, std::memory_order_release);
    g_gpu.any_post_submit_pending.store(false, std::memory_order_release);
    g_gpu.status_note.clear();
}

bool EnsureEotfPipelinesLocked(device *dev) {
    if (g_gpu.eotf_initialized) return true;
    if (g_gpu.eotf_init_failed) return false;

    sampler_desc pt_desc(filter_mode::min_mag_mip_point, texture_address_mode::clamp,
                         texture_address_mode::clamp, texture_address_mode::clamp);
    sampler_desc ln_desc(filter_mode::min_mag_linear_mip_point, texture_address_mode::clamp,
                         texture_address_mode::clamp, texture_address_mode::clamp);
    if (!dev->create_sampler(pt_desc, &g_gpu.smp_point) ||
        !dev->create_sampler(ln_desc, &g_gpu.smp_linear)) {
        DestroyEotfGpuLocked(dev);
        g_gpu.eotf_init_failed = true;
        return false;
    }

    if (!CreateEotfStage(dev, 2, 7, fo32_eotf_dxil::kSetupBlob, "CS_SetupAndClear", g_gpu.st_setup) ||
        !CreateEotfStage(dev, 3, 4, fo32_eotf_dxil::kBuildBlob, "CS_BuildRowHistogram", g_gpu.st_build) ||
        !CreateEotfStage(dev, 8, 8, fo32_eotf_dxil::kSolveBlob, "CS_SolveSmoothAndBuildLUT", g_gpu.st_solve) ||
        !CreateEotfStage(dev, 3, 1, fo32_eotf_dxil::kHlHBlob,   "CS_HL_ExtractAndBilateralH", g_gpu.st_hl_h) ||
        !CreateEotfStage(dev, 2, 1, fo32_eotf_dxil::kHlVBlob,     "CS_HL_BilateralV", g_gpu.st_hl_v) ||
        !CreateEotfStage(dev, 8, 1, fo32_eotf_dxil::kMainBlob,    "CS_MainBoost", g_gpu.st_main) ||
        !CreateEotfStage(dev, 4, 1, fo32_eotf_dxil::kInvShotBlob, "CS_InverseBoostForScreenshot", g_gpu.st_inv_shot) ||
        !CreateEotfStage(dev, 1, 1, fo32_eotf_dxil::kHudAplBlob,  "CS_MeasureHudAplDelta", g_gpu.st_hud_apl)) {
        DestroyEotfGpuLocked(dev);
        g_gpu.eotf_init_failed = true;
        return false;
    }

    auto try_eotf_spec = [&](pipeline_layout layout, const fo32_eotf_dxil::ShaderBlob &blob, const char *name, pipeline &out_p) {
        if (!CreateComputePipelineFromDxil(dev, layout, blob.dxil, blob.dxil_size, name, out_p))
            out_p = { 0 };
    };
    try_eotf_spec(g_gpu.st_hl_h.layout, fo32_eotf_dxil::kHlHPqBlob,          "CS_HL_H_PQ",          g_gpu.pipe_hl_h_pq);
    try_eotf_spec(g_gpu.st_hl_h.layout, fo32_eotf_dxil::kHlHScrgbBlob,       "CS_HL_H_scRGB",       g_gpu.pipe_hl_h_scrgb);
    try_eotf_spec(g_gpu.st_main.layout, fo32_eotf_dxil::kMainPqCleanBlob,    "CS_Main_PQ_Clean",    g_gpu.pipe_main_pq_clean);
    try_eotf_spec(g_gpu.st_main.layout, fo32_eotf_dxil::kMainScrgbCleanBlob, "CS_Main_scRGB_Clean", g_gpu.pipe_main_scrgb_clean);

    g_gpu.d3d12_typed_uav_load = CheckD3D12TypedUavLoadSupport(dev);
    if (g_gpu.d3d12_typed_uav_load) {
        if (!CreateEotfStage(dev, 7, 1, fo32_eotf_dxil::kMainInPlaceBlob, "CS_MainBoostInPlace", g_gpu.st_main_inplace)) {
            g_gpu.st_main_inplace = {};
        } else {
            try_eotf_spec(g_gpu.st_main_inplace.layout, fo32_eotf_dxil::kMainInPlacePqFastBlob,    "CS_MainIP_PQ_Fast",    g_gpu.pipe_main_ip_pq_fast);
            try_eotf_spec(g_gpu.st_main_inplace.layout, fo32_eotf_dxil::kMainInPlacePqFullBlob,    "CS_MainIP_PQ_Full",    g_gpu.pipe_main_ip_pq_full);
            try_eotf_spec(g_gpu.st_main_inplace.layout, fo32_eotf_dxil::kMainInPlaceScrgbFastBlob, "CS_MainIP_scRGB_Fast", g_gpu.pipe_main_ip_scrgb_fast);
            try_eotf_spec(g_gpu.st_main_inplace.layout, fo32_eotf_dxil::kMainInPlaceScrgbFullBlob, "CS_MainIP_scRGB_Full", g_gpu.pipe_main_ip_scrgb_full);
        }
    }

    if (dev->check_capability(device_caps::copy_query_heap_results)) {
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

    g_gpu.dev = dev;
    g_gpu.eotf_initialized = true;
    return true;
}

bool EnsureEotfPersistentTexturesLocked(device *dev) {
    if (g_gpu.eotf_persistent_ready) return true;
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
        CreateTex(dev, 4,    1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_neural_state,   "FO32_NeuralState") &&
        CreateTex(dev, 4,    1,  format::r32_float,          rw_usage, init_uav, true, true, g_gpu.tex_hud_apl,        "FO32_HudAplState");

    if (!ok) {
        DestroyEotfPersistentTexturesLocked(dev);
        return false;
    }
    g_gpu.eotf_persistent_ready = true;
    return true;
}

bool EnsureEotfResolutionTexturesLocked(command_queue *queue, device *dev, uint32_t w, uint32_t h, format fmt) {
    (void)queue;
    const format norm_fmt = NormalizeColorViewFormat(fmt);
    if (w == 0 || h == 0 || norm_fmt == format::unknown) return false;

    if (g_gpu.eotf_res_w != w || g_gpu.eotf_res_h != h) {
        DestroyEotfResolutionTexturesLocked(dev, true);

        const uint32_t tile_y = (h + 31u) / 32u;
        const uint32_t row_tex_h = tile_y * 16u;
        const uint32_t half_w = (w + 1u) / 2u;
        const uint32_t half_h = (h + 1u) / 2u;
        constexpr auto rw_usage = resource_usage::shader_resource | resource_usage::unordered_access;
        constexpr auto init_uav = resource_usage::unordered_access;

        const bool ok =
            CreateTex(dev, 17, row_tex_h, format::r32_sint, rw_usage, init_uav, true, true, g_gpu.tex_row_hist_count,    "FO32_RowHistCount") &&
            CreateTex(dev, 16, row_tex_h, format::r32_sint, rw_usage, init_uav, true, true, g_gpu.tex_row_hist_offset10, "FO32_RowHistOffset10") &&
            CreateTex(dev, 16, row_tex_h, format::r32_sint, rw_usage, init_uav, true, true, g_gpu.tex_row_hist_max_nits, "FO32_RowHistMaxNits") &&
            CreateTex(dev, 1,  tile_y,    format::r32_sint, rw_usage, init_uav, true, true, g_gpu.tex_row_meta,          "FO32_RowMeta") &&
            CreateTex(dev, half_w, half_h, format::r16_float, rw_usage, init_uav, true, true, g_gpu.tex_hlpq_a,          "FO32_HLPQ_A") &&
            CreateTex(dev, half_w, half_h, format::r16_float, rw_usage, init_uav, true, true, g_gpu.tex_hlpq_b,          "FO32_HLPQ_B");

        if (!ok) {
            DestroyEotfResolutionTexturesLocked(dev, true);
            return false;
        }
        g_gpu.eotf_res_w = w;
        g_gpu.eotf_res_h = h;
    }

    if (g_gpu.eotf_io.width != w || g_gpu.eotf_io.height != h || g_gpu.eotf_io.fmt != norm_fmt ||
        !g_gpu.eotf_io.src[0].valid() || !g_gpu.eotf_io.src[1].valid() || !g_gpu.eotf_io.out_boost.valid()) {
        DestroyTargetSrvCacheLocked(dev, true);
        RetireTexLocked(dev, g_gpu.eotf_io.src[0], true);
        RetireTexLocked(dev, g_gpu.eotf_io.src[1], true);
        RetireTexLocked(dev, g_gpu.eotf_io.out_boost, true);
        RetireTexLocked(dev, g_gpu.eotf_io.shot_backup, true);

        for (int s = 0; s < 2; ++s) {
            if (!CreateTex(dev, w, h, norm_fmt,
                           resource_usage::shader_resource | resource_usage::copy_dest | resource_usage::copy_source,
                           resource_usage::shader_resource, true, false, g_gpu.eotf_io.src[s],
                           s == 0 ? "FO32_IoSrc0" : "FO32_IoSrc1")) {
                DestroyEotfResolutionTexturesLocked(dev, true);
                return false;
            }
        }
        if (!CreateTex(dev, w, h, norm_fmt,
                       resource_usage::shader_resource | resource_usage::unordered_access | resource_usage::copy_source | resource_usage::copy_dest,
                       resource_usage::unordered_access, true, true, g_gpu.eotf_io.out_boost, "FO32_OutBoost")) {
            DestroyEotfResolutionTexturesLocked(dev, true);
            return false;
        }
        g_gpu.eotf_io.width = w;
        g_gpu.eotf_io.height = h;
        g_gpu.eotf_io.fmt = norm_fmt;
        g_gpu.eotf_io.last_captured_slot = -1;
        g_gpu.eotf_io.next_capture_slot = 0;
        g_gpu.eotf_io.slot_fence_token[0] = 0;
        g_gpu.eotf_io.slot_fence_token[1] = 0;
        g_gpu.eotf_io.slot_fence_val[0] = 0;
        g_gpu.eotf_io.slot_fence_val[1] = 0;
        g_gpu.eotf_io.slot_needs_post_signal[0] = false;
        g_gpu.eotf_io.slot_needs_post_signal[1] = false;
        g_gpu.eotf_io.slot_reader_token[0] = 0;
        g_gpu.eotf_io.slot_reader_token[1] = 0;
        g_gpu.eotf_io.slot_reader_val[0] = 0;
        g_gpu.eotf_io.slot_reader_val[1] = 0;
        g_gpu.eotf_io.slot_valid[0] = false;
        g_gpu.eotf_io.slot_valid[1] = false;
        UpdateAnyPostSubmitPendingLocked();
    }

    return true;
}

void DispatchEotfStage(command_list *cmd, const EotfStageGpu &st, const EotfAddonCB &cb,
                       const resource_view *srvs, uint32_t srv_count,
                       const resource_view *uavs, uint32_t uav_count,
                       const sampler *smps,
                       uint32_t dx, uint32_t dy, uint32_t dz) {
    cmd->bind_pipeline(pipeline_stage::all_compute, st.pipe);
    cmd->push_constants(shader_stage::compute, st.layout, 0, 0,
                        static_cast<uint32_t>(sizeof(EotfAddonCB) / sizeof(uint32_t)), &cb);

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

void RecordFullResRtvDraw(CmdTrack *tr, uint64_t res_handle) {
    if (!res_handle || EotfPausedForStandalone()) return;
    const int eotf_timing = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
    if (eotf_timing == 1 || !EotfActive()) return;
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
            if (bw == 0 || bh == 0 || bbf == format::unknown ||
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
            g_det.NoteSwapchainBackbufferDraw(nullptr, 0);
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
    if (!dest_handle || EotfPausedForStandalone()) return;
    const int eotf_timing = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
    if (eotf_timing == 1 || !EotfActive()) return;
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
            dest_fullres = (bw != 0 && bh != 0 && bbf != format::unknown &&
                            it->second.width == bw && it->second.height == bh &&
                            IsSwapchainHdrFormat(it->second.fmt));
            copy_bw = bw;
            copy_bh = bh;
        }
    }
    if (!dest_fullres) return;
    const bool is_full_copy = IsFullSubresourceCopy(src_box, dst_box, src_subresource, dst_subresource, copy_bw, copy_bh);
    const bool allow_derived = (eotf_timing == 0) ||
        (eotf_timing == 2 && g_det.any_slot_video_mode_fast.load(std::memory_order_acquire));
    if (g_det.HandleCopyWrite(cmd, source_handle, dest_handle, is_full_copy,
                              allow_derived, IsEotfDiagLogActive(), "WuWa_GlareBloom_EOTF"))
        return;

    if (tr)
        tr->MarkWritten(dest_handle);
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
    if (!IsD3D12Device(dev)) return {};
    const resource res = dev->get_resource_from_view(view);
    if (!res.handle) return {};
    const resource_desc desc = dev->get_resource_desc(res);
    bool is_hdr_2d = false;
    if (desc.type == resource_type::texture_2d && desc.texture.samples <= 1 &&
        desc.texture.width >= 640 && desc.texture.height >= 360 &&
        IsSwapchainHdrFormat(desc.texture.format)) {
        bool is_internal = false;
        {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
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

uint64_t ResolveViewToRes(device *dev, resource_view view) {
    const CachedViewInfo info = ResolveViewInfo(dev, view);
    return info.is_hdr_2d ? info.res : 0ull;
}

void OnInitResource(device *dev, const resource_desc &desc, const subresource_data *, resource_usage, resource res) {
    if (t_in_addon_dispatch || !res.handle || !IsPrimaryDevice(dev)) return;
    if (desc.type != resource_type::texture_2d || desc.texture.samples > 1) return;
    if (desc.texture.width < 640 || desc.texture.height < 360) return;
    if (!IsSwapchainHdrFormat(desc.texture.format)) return;

    {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        if (IsOwnInternalTextureHandleLocked(res.handle))
            return;
    }

    std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
    g_fullres_resources[res.handle] = { desc.texture.width, desc.texture.height, desc.texture.format };
}

void OnDestroyResourceEotfCleanup(resource res) {
    if (!res.handle) return;
    const uint64_t rh = res.handle;
    bool in_fullres = false;
    bool in_views   = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        in_fullres = (g_fullres_resources.find(rh) != g_fullres_resources.end());
        in_views   = (g_res_to_views.find(rh) != g_res_to_views.end());
    }
    const bool maybe_det = in_fullres ||
                           g_det.MayBeLockedRingFast(rh) ||
                           g_det.MayBeBoostedFast(rh) ||
                           g_det.MayBeDerivedFast(rh);
    if (!in_fullres && !in_views && !maybe_det)
        return;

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
    if (t_in_addon_dispatch || !res.handle || !view.handle || !IsPrimaryDevice(dev)) return;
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
                std::lock_guard<std::mutex> glock(g_gpu_mutex);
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

bool RunEotfOnTarget(command_list *cmd, command_queue *queue_for_wait, device *dev,
                     resource target_res, resource_usage target_state,
                     bool is_immediate, bool capture_only,
                     bool is_before_hud = false,
                     bool is_renodx_preui_intermediate = false,
                     const std::vector<DerivedReplayTarget> *hudless_replays = nullptr,
                     HudlessReplayStats *out_hl_stats = nullptr,
                     bool force_clean_copy = false) {
    if (!cmd || !target_res.handle || !IsD3D12Device(dev))
        return false;

    const resource_desc tdesc = dev->get_resource_desc(target_res);
    if (tdesc.type != resource_type::texture_2d || tdesc.texture.samples > 1 ||
        !IsSwapchainHdrFormat(tdesc.texture.format))
        return false;

    bool is_swapchain_bb = false;
    if (!is_before_hud) {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        is_swapchain_bb = (g_swapchain_backbuffers.find(target_res.handle) != g_swapchain_backbuffers.end());
    }

    EotfConfig cfg_snap;
    float eff_rolloff = fo32_runtime::kMonitorDefaultRollOffNits;
    float eff_ui = 203.0f;
    int eff_gamma = 1;
    bool found_renodx = false;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        cfg_snap = g_eotf_cfg;
        eff_rolloff = EffectiveEotfRollOffNitsLocked();
        eff_ui = EffectiveUINitsLocked();
        eff_gamma = EffectivePreUIGammaLocked();
        found_renodx = g_found_renodx_keys;
    }

    const format norm_fmt = NormalizeColorViewFormat(tdesc.texture.format);
    const color_space bb_cs_now = ResolveSwapchainColorSpace();
    const format bb_fmt_now = static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire));
    const bool bb_is_hdr = ComputeSwapchainIsHdr(bb_cs_now, bb_fmt_now);
    const bool has_renodx_preui = found_renodx || g_renodx_module_loaded.load(std::memory_order_relaxed);
    const int eff_mode = (is_renodx_preui_intermediate && norm_fmt == format::r16g16b16a16_float &&
                          has_renodx_preui && bb_is_hdr && cfg_snap.hdr_input_mode == 0)
        ? 4 // APL_MODE_RENODX_PREUI
        : ResolveEffectiveEotfInputMode(tdesc.texture.format, cfg_snap.hdr_input_mode);

    if (eff_mode >= 2 && !cfg_snap.show_osd)
        return false;

    // Under Before HUD (3D Only), simply leave the 3D scene un-boosted for the single claimed clean frame.
    if (is_before_hud && cfg_snap.exclude_from_screenshots && capture_only) {
        return true;
    }

    std::lock_guard<std::mutex> glock(g_gpu_mutex);
    if (!EnsureEotfPipelinesLocked(dev) ||
        !EnsureEotfPersistentTexturesLocked(dev) ||
        !EnsureEotfResolutionTexturesLocked(queue_for_wait, dev, tdesc.texture.width, tdesc.texture.height, tdesc.texture.format))
        return false;

    if (is_immediate) {
        g_gpu.last_imm_src_slot = -1;
        g_gpu.last_imm_ts_slot = -1;
        if (queue_for_wait && !IsForeignWriterIdleForImmediateLocked(dev, queue_for_wait))
            return false;
    } else if (!capture_only) {
        if (!IsForeignWriterIdleForWorkerLocked(dev))
            return false;
    }

    if (is_before_hud && target_state == resource_usage::render_target)
        cmd->bind_render_targets_and_depth_stencil(0, nullptr, { 0 });

    const bool need_clean_shot_copy =
        !is_before_hud &&
        cfg_snap.exclude_from_screenshots && (capture_only || force_clean_copy);

    const resource_view direct_srv = (!need_clean_shot_copy)
        ? GetOrCreateTargetSrvLocked(dev, target_res, tdesc, is_swapchain_bb)
        : resource_view{ 0 };
    const bool use_direct_target_srv = (direct_srv.handle != 0);

    Tex2D &out_tex = g_gpu.eotf_io.out_boost;
    CmdTrack *tr = (!is_immediate) ? cmd->get_private_data<CmdTrack>() : nullptr;

    const auto slot_reader_busy = [&](int s) -> bool {
        return g_gpu.eotf_io.slot_reader_val[s] != 0 &&
               !IsQueueFenceCompletedLocked(dev, g_gpu.eotf_io.slot_reader_token[s], g_gpu.eotf_io.slot_reader_val[s]);
    };

    int captured_src_slot = -1;
    resource_view active_src_srv = direct_srv;
    if (!use_direct_target_srv) {
        int slot = g_gpu.eotf_io.next_capture_slot & 1;
        if (slot_reader_busy(slot)) {
            const int alt = slot ^ 1;
            if (!slot_reader_busy(alt))
                slot = alt;
            else
                return false;
        }
        g_gpu.eotf_io.next_capture_slot = slot ^ 1;
        g_gpu.eotf_io.slot_reader_token[slot] = 0;
        g_gpu.eotf_io.slot_reader_val[slot]   = 0;
        g_gpu.eotf_io.slot_needs_post_signal[slot] = false;
        Tex2D &src_tex = g_gpu.eotf_io.src[slot];

        // Capture un-boosted native frame (RenoDX + WuWa Glare + HUD) into eotf_io.src[slot]
        const resource bar_res[2] = { target_res, src_tex.res };
        const resource_usage old_st[2] = { target_state, resource_usage::shader_resource };
        const resource_usage new_st[2] = { resource_usage::copy_source, resource_usage::copy_dest };
        EmitSafeBarriers(cmd, 2, bar_res, old_st, new_st);
        cmd->copy_resource(target_res, src_tex.res);
        const resource_usage post_st[2] = { target_state, resource_usage::shader_resource };
        EmitSafeBarriers(cmd, 2, bar_res, new_st, post_st);

        active_src_srv = src_tex.srv;
        if (tr)
            tr->touched_eotf_gpu_state = true;
        if (!is_before_hud) {
            captured_src_slot = slot;
            if (tr) {
                tr->pending_src_slot = slot;
            } else if (is_immediate && queue_for_wait) {
                g_gpu.eotf_io.last_captured_slot = slot;
                g_gpu.eotf_io.slot_valid[slot] = true;
                g_gpu.eotf_io.slot_fence_token[slot] = 0;
                g_gpu.eotf_io.slot_fence_val[slot] = 0;
                g_gpu.eotf_io.slot_needs_post_signal[slot] = false;
                g_gpu.last_imm_src_slot = slot;
            }
        }
    } else if (!g_shot_ctrl.IsCaptureActive()) {
        // Normal zero-copy frame: do not expose stale eotf_io.src buffers from an older scene
        g_gpu.eotf_io.slot_valid[0] = false;
        g_gpu.eotf_io.slot_valid[1] = false;
        g_gpu.eotf_io.slot_needs_post_signal[0] = false;
        g_gpu.eotf_io.slot_needs_post_signal[1] = false;
        g_gpu.eotf_io.last_captured_slot = -1;
        UpdateAnyPostSubmitPendingLocked();
    }

    const bool any_work = ComputeEotfNeed(cfg_snap);
    const bool is_hdr_mode = (eff_mode == 0 || eff_mode == 1 || eff_mode == 4);
    if (!capture_only && any_work && (is_hdr_mode || cfg_snap.show_osd) && active_src_srv.handle) {
        if (tr)
            tr->touched_eotf_gpu_state = true;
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
            EmitSafeBarrier(cmd, target_res, target_state, resource_usage::shader_resource);

        const bool need_clear_stale_hud = is_before_hud &&
            g_hud_apl_clear_pending.exchange(false, std::memory_order_acq_rel);
        const uint64_t cur_settings_gen = g_eotf_settings_gen.load(std::memory_order_acquire);
        const uint32_t cb_settings_flags =
            (g_gpu.last_applied_eotf_settings_gen != cur_settings_gen)
                ? fo32_runtime::kCbFlagInstantSettingsSnap
                : 0u;
        g_gpu.last_applied_eotf_settings_gen = cur_settings_gen;
        const uint32_t elapsed_tenth_ms = fo32_runtime::GetMeasurementClockTenthMs();
        const EotfAddonCB cb = BuildEotfAddonCB(tdesc.texture.width, tdesc.texture.height,
                                                cfg_snap, eff_rolloff, eff_mode, elapsed_tenth_ms,
                                                eff_ui, eff_gamma, 0u,
                                                (is_before_hud && !need_clear_stale_hud) ? 1u : 0u,
                                                cb_settings_flags);
        const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };

        // Pass 1: CS_SetupAndClear
        {
            const resource bar_srv[2] = { g_gpu.tex_apl_instant.res, g_gpu.tex_apl.res };
            const resource_usage u_uav[2] = { resource_usage::unordered_access, resource_usage::unordered_access };
            const resource_usage u_srv[2] = { resource_usage::shader_resource, resource_usage::shader_resource };
            EmitSafeBarriers(cmd, 2, bar_srv, u_uav, u_srv);

            const resource_view srvs[2] = { g_gpu.tex_apl_instant.srv, g_gpu.tex_apl.srv };
            const resource_view uavs[7] = {
                g_gpu.tex_apl_clock.uav, g_gpu.tex_apl_prev.uav, g_gpu.tex_fast_pq_nits.uav,
                g_gpu.tex_row_hist_count.uav, g_gpu.tex_row_hist_offset10.uav,
                g_gpu.tex_row_hist_max_nits.uav, g_gpu.tex_row_meta.uav
            };
            DispatchEotfStage(cmd, g_gpu.st_setup, cb, srvs, 2, uavs, 7, smps, 1, 1, 1);
            EmitSafeBarriers(cmd, 2, bar_srv, u_srv, u_uav);
        }

        // Pass 2: CS_BuildRowHistogram
        {
            const resource bar_srv[2] = { g_gpu.tex_apl_prev.res, g_gpu.tex_fast_pq_nits.res };
            const resource_usage u_uav[2] = { resource_usage::unordered_access, resource_usage::unordered_access };
            const resource_usage u_srv[2] = { resource_usage::shader_resource, resource_usage::shader_resource };
            EmitSafeBarriers(cmd, 2, bar_srv, u_uav, u_srv);

            const resource bar_rw[4] = {
                g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res
            };
            const resource_usage u_uav4[4] = {
                resource_usage::unordered_access, resource_usage::unordered_access,
                resource_usage::unordered_access, resource_usage::unordered_access
            };
            EmitSafeBarriers(cmd, 4, bar_rw, u_uav4, u_uav4);

            const resource_view srvs[3] = { active_src_srv, g_gpu.tex_apl_prev.srv, g_gpu.tex_fast_pq_nits.srv };
            const resource_view uavs[4] = {
                g_gpu.tex_row_hist_count.uav, g_gpu.tex_row_hist_offset10.uav,
                g_gpu.tex_row_hist_max_nits.uav, g_gpu.tex_row_meta.uav
            };
            DispatchEotfStage(cmd, g_gpu.st_build, cb, srvs, 3, uavs, 4, smps,
                              cb.TileCountX, cb.RollingRowSlots, 1);
            EmitSafeBarriers(cmd, 2, bar_srv, u_srv, u_uav);
        }

        // Pass 3: CS_SolveSmoothAndBuildLUT
        {
            const resource bar_srv[7] = {
                g_gpu.tex_apl_prev.res, g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res, g_gpu.tex_apl_clock.res,
                g_gpu.tex_hud_apl.res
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
            EmitSafeBarriers(cmd, 7, bar_srv, u_uav, u_srv);

            const resource_view srvs[8] = {
                active_src_srv, g_gpu.tex_apl_prev.srv, g_gpu.tex_row_hist_count.srv,
                g_gpu.tex_row_hist_offset10.srv, g_gpu.tex_row_hist_max_nits.srv,
                g_gpu.tex_row_meta.srv, g_gpu.tex_apl_clock.srv,
                g_gpu.tex_hud_apl.srv
            };
            const resource_view uavs[8] = {
                g_gpu.tex_apl.uav, g_gpu.tex_boost_params.uav, g_gpu.tex_apl_instant.uav,
                g_gpu.tex_pq_frame_nits.uav, g_gpu.tex_pq_frame_boost.uav,
                g_gpu.tex_neural_prev.uav, g_gpu.tex_neural_clock.uav, g_gpu.tex_neural_state.uav
            };
            DispatchEotfStage(cmd, g_gpu.st_solve, cb, srvs, 8, uavs, 8, smps, 2, 1, 1);

            // Restore Pass-3 SRVs back to UAV AND emit explicit inter-frame UAV barriers on persistent
            // neural motion textures (`tex_neural_prev`, `tex_neural_clock`) that stay in UAV across frames.
            const resource bar_post_solve[9] = {
                g_gpu.tex_apl_prev.res, g_gpu.tex_row_hist_count.res, g_gpu.tex_row_hist_offset10.res,
                g_gpu.tex_row_hist_max_nits.res, g_gpu.tex_row_meta.res, g_gpu.tex_apl_clock.res,
                g_gpu.tex_hud_apl.res,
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
            EmitSafeBarriers(cmd, 9, bar_post_solve, post_solve_old, post_solve_new);
        }

        // Passes 4-6: Highlight Contrast + CS_MainBoost
        {
            const bool run_main_bilateral = (cfg_snap.boost_mode != 0 && cfg_snap.enable_eotf_boost &&
                                             cfg_snap.highlight_contrast_strength > 0.01f && eff_rolloff > 0.0f);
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
            EmitSafeBarriers(cmd, run_main_bilateral ? 6u : 7u, bar_main, u_uav, u_srv);

            if (run_main_bilateral) {
                const auto sel_hl_h = [&](const EotfAddonCB &c) -> EotfStageGpu {
                    if (c.EffectiveInputMode == 1 && g_gpu.pipe_hl_h_pq.handle)
                        return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_pq };
                    if (c.EffectiveInputMode == 0 && g_gpu.pipe_hl_h_scrgb.handle)
                        return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_scrgb };
                    return g_gpu.st_hl_h;
                };
                const resource_view srvs_h[3] = { active_src_srv, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv };
                const resource_view uavs_h[1] = { g_gpu.tex_hlpq_b.uav };
                DispatchEotfStage(cmd, sel_hl_h(cb), cb, srvs_h, 3, uavs_h, 1, smps,
                                  (cb.HalfWidth + 31u) / 32u, (cb.HalfHeight + 3u) / 4u, 1);

                EmitSafeBarrier(cmd, g_gpu.tex_hlpq_b.res, resource_usage::unordered_access, resource_usage::shader_resource);
                const resource_view srvs_v[2] = { g_gpu.tex_hlpq_b.srv, g_gpu.tex_boost_params.srv };
                const resource_view uavs_v[1] = { g_gpu.tex_hlpq_a.uav };
                DispatchEotfStage(cmd, g_gpu.st_hl_v, cb, srvs_v, 2, uavs_v, 1, smps,
                                  (cb.HalfWidth + 15u) / 16u, (cb.HalfHeight + 127u) / 128u, 1);
                EmitSafeBarrierPair(cmd,
                    g_gpu.tex_hlpq_b.res, resource_usage::shader_resource, resource_usage::unordered_access,
                    g_gpu.tex_hlpq_a.res, resource_usage::unordered_access, resource_usage::shader_resource);
            }

            const auto sel_eotf_hl_h = [&](const EotfAddonCB &c) -> EotfStageGpu {
                if (c.EffectiveInputMode == 1 && g_gpu.pipe_hl_h_pq.handle)
                    return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_pq };
                if (c.EffectiveInputMode == 0 && g_gpu.pipe_hl_h_scrgb.handle)
                    return { g_gpu.st_hl_h.layout, g_gpu.pipe_hl_h_scrgb };
                return g_gpu.st_hl_h;
            };
            const auto sel_eotf_main = [&](const EotfAddonCB &c) -> EotfStageGpu {
                if (c.ShowOSD == 0u && c.EnableSplitScreenCompare == 0u &&
                    (c.EnableNearBlackLift == 0u || c.NearBlackLiftNits <= 1e-6f)) {
                    if (c.EffectiveInputMode == 1 && g_gpu.pipe_main_pq_clean.handle)
                        return { g_gpu.st_main.layout, g_gpu.pipe_main_pq_clean };
                    if (c.EffectiveInputMode == 0 && g_gpu.pipe_main_scrgb_clean.handle)
                        return { g_gpu.st_main.layout, g_gpu.pipe_main_scrgb_clean };
                }
                return g_gpu.st_main;
            };
            const auto sel_eotf_main_ip = [&](const EotfAddonCB &c) -> EotfStageGpu {
                if (c.ShowOSD == 0u && c.EnableSplitScreenCompare == 0u &&
                    (c.EnableNearBlackLift == 0u || c.NearBlackLiftNits <= 1e-6f)) {
                    const bool fast_ok = (c.BoostMode == 0u || c.HighlightContrastStrength <= 0.01f || c.BoostRollOff <= 0.0f);
                    if (c.EffectiveInputMode == 1) {
                        const pipeline p = fast_ok ? g_gpu.pipe_main_ip_pq_fast : g_gpu.pipe_main_ip_pq_full;
                        if (p.handle) return { g_gpu.st_main_inplace.layout, p };
                    } else if (c.EffectiveInputMode == 0) {
                        const pipeline p = fast_ok ? g_gpu.pipe_main_ip_scrgb_fast : g_gpu.pipe_main_ip_scrgb_full;
                        if (p.handle) return { g_gpu.st_main_inplace.layout, p };
                    }
                }
                return g_gpu.st_main_inplace;
            };

            const resource_view direct_uav = (use_direct_target_srv && !need_clean_shot_copy &&
                                              !cfg_snap.enable_neural_sharpen && g_gpu.st_main_inplace.pipe.handle != 0)
                ? GetOrCreateTargetUavLocked(dev, target_res, tdesc, is_swapchain_bb)
                : resource_view{ 0 };
            if (out_hl_stats)
                out_hl_stats->main_used_uav = (direct_uav.handle != 0);
            if (direct_uav.handle != 0) {
                EmitSafeBarrier(cmd, target_res, resource_usage::shader_resource, resource_usage::unordered_access);
                const resource_view srvs_ip[7] = {
                    g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                    g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                    g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                };
                const resource_view uavs_ip[1] = { direct_uav };
                DispatchEotfStage(cmd, sel_eotf_main_ip(cb), cb, srvs_ip, 7, uavs_ip, 1, smps,
                                  (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1);

                if (is_before_hud && g_gpu.st_hud_apl.pipe.handle != 0 && g_gpu.tex_hud_apl.uav.handle != 0) {
                    // Measure post-boost Pre-UI 3D APL (Pass 0) so Post-UI Pass 1 can isolate exact HUD APL delta
                    EmitSafeBarrier(cmd, target_res, resource_usage::unordered_access, resource_usage::shader_resource);
                    const resource_view srvs_hud[1] = { active_src_srv };
                    const resource_view uavs_hud[1] = { g_gpu.tex_hud_apl.uav };
                    if (need_clear_stale_hud) {
                        EotfAddonCB cb_clear = cb;
                        cb_clear.HudMeasurePass = 2u;
                        DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb_clear, srvs_hud, 1, uavs_hud, 1, smps, 1, 1, 1);
                        EmitSafeBarrier(cmd, g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access);
                    }
                    EotfAddonCB cb_hud = cb;
                    cb_hud.HudMeasurePass = 0u;
                    DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb_hud, srvs_hud, 1, uavs_hud, 1, smps, 1, 1, 1);
                    EmitSafeBarrier(cmd, g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access);
                    EmitSafeBarrier(cmd, target_res, resource_usage::shader_resource, target_state);
                    g_need_postui_hud_measure.store(true, std::memory_order_release);
                    g_hud_apl_cleared.store(false, std::memory_order_release);
                } else {
                    EmitSafeBarrier(cmd, target_res, resource_usage::unordered_access, target_state);
                }
            } else {
                const resource_view srvs_m[8] = {
                    active_src_srv, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                    g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                    g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                };
                const resource_view uavs_m[1] = { out_tex.uav };
                DispatchEotfStage(cmd, sel_eotf_main(cb), cb, srvs_m, 8, uavs_m, 1, smps,
                                  (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1);

                const resource copy_res[2] = { out_tex.res, target_res };
                const resource_usage target_cur_st = use_direct_target_srv ? resource_usage::shader_resource : target_state;
                const resource_usage copy_old[2] = { resource_usage::unordered_access, target_cur_st };
                const resource_usage copy_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
                EmitSafeBarriers(cmd, 2, copy_res, copy_old, copy_mid);
                cmd->copy_resource(out_tex.res, target_res);
                if (is_before_hud && g_gpu.st_hud_apl.pipe.handle != 0 && g_gpu.tex_hud_apl.uav.handle != 0 && out_tex.srv.handle != 0) {
                    const resource_usage copy_done[2] = { resource_usage::shader_resource, target_state };
                    EmitSafeBarriers(cmd, 2, copy_res, copy_mid, copy_done);
                    const resource_view srvs_hud[1] = { out_tex.srv };
                    const resource_view uavs_hud[1] = { g_gpu.tex_hud_apl.uav };
                    if (need_clear_stale_hud) {
                        EotfAddonCB cb_clear = cb;
                        cb_clear.HudMeasurePass = 2u;
                        DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb_clear, srvs_hud, 1, uavs_hud, 1, smps, 1, 1, 1);
                        EmitSafeBarrier(cmd, g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access);
                    }
                    EotfAddonCB cb_hud = cb;
                    cb_hud.HudMeasurePass = 0u;
                    DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb_hud, srvs_hud, 1, uavs_hud, 1, smps, 1, 1, 1);
                    EmitSafeBarrierPair(cmd,
                        g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access,
                        out_tex.res, resource_usage::shader_resource, resource_usage::unordered_access);
                    g_need_postui_hud_measure.store(true, std::memory_order_release);
                    g_hud_apl_cleared.store(false, std::memory_order_release);
                } else {
                    const resource_usage copy_done[2] = { resource_usage::unordered_access, target_state };
                    EmitSafeBarriers(cmd, 2, copy_res, copy_mid, copy_done);
                }
            }

            // Multi-handoff DLSS-G consistency: replay Pass 6 using the exact solved frame LUT onto
            // Streamline's pre-UI HUDLess leaf copies (rebuilding half-res bilateral base ONCE per unique
            // pre-UI snapshot, ordering UAV-capable primaries first, batching barriers, and DMA-copying
            // boosted output to pixel-identical sibling leaves).
            if (!is_before_hud && hudless_replays && !hudless_replays->empty()) {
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
                    const int h_mode = ResolveEffectiveEotfInputMode(hdesc.texture.format, cfg_snap.hdr_input_mode);
                    if (h_mode != 0 && h_mode != 1)
                        continue;
                    if (h_mode == 1 && eff_mode != 1)
                        continue; // PQ LUTs (tex_pq_frame_nits / tex_pq_frame_boost) were not built for non-PQ main pass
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

                // Pick an idle eotf_io.src scratch slot that NEVER clobbers the Post-UI clean screenshot slot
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

                    EotfAddonCB cb_h = cb;
                    cb_h.EffectiveInputMode = pe.h_mode;
                    cb_h.ShowOSD = 0u;
                    cb_h.UseHudAplDelta = 0u;

                    resource_usage cur_h_st = ht.state;
                    bool scratch_copied = false;
                    const auto copy_ht_to_scratch = [&]() -> bool {
                        if (scratch_copied) return true;
                        if (hl_scratch_slot < 0 || need_clean_shot_copy || g_shot_ctrl.IsCaptureActive() ||
                            !g_gpu.eotf_io.src[hl_scratch_slot].srv.handle || h_norm_fmt != g_gpu.eotf_io.fmt)
                            return false;
                        Tex2D &hl_scratch_tex = g_gpu.eotf_io.src[hl_scratch_slot];
                        // Invalidate clean-screenshot state on the scratch slot so Pre-UI HUDLess pixels
                        // can never be served as a Post-UI clean screenshot on Present.
                        g_gpu.eotf_io.slot_valid[hl_scratch_slot] = false;
                        g_gpu.eotf_io.slot_needs_post_signal[hl_scratch_slot] = false;
                        if (g_gpu.eotf_io.last_captured_slot == hl_scratch_slot)
                            g_gpu.eotf_io.last_captured_slot = (captured_src_slot >= 0) ? captured_src_slot : -1;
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
                            hl_src = g_gpu.eotf_io.src[hl_scratch_slot].srv;
                        }
                        if (hl_src.handle != 0) {
                            EmitSafeBarrier(cmd, g_gpu.tex_hlpq_a.res, resource_usage::shader_resource, resource_usage::unordered_access);
                            const resource_view srvs_h[3] = { hl_src, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv };
                            const resource_view uavs_h[1] = { g_gpu.tex_hlpq_b.uav };
                            DispatchEotfStage(cmd, sel_eotf_hl_h(cb_h), cb_h, srvs_h, 3, uavs_h, 1, smps,
                                              (cb_h.HalfWidth + 31u) / 32u, (cb_h.HalfHeight + 3u) / 4u, 1);

                            EmitSafeBarrier(cmd, g_gpu.tex_hlpq_b.res, resource_usage::unordered_access, resource_usage::shader_resource);
                            const resource_view srvs_v[2] = { g_gpu.tex_hlpq_b.srv, g_gpu.tex_boost_params.srv };
                            const resource_view uavs_v[1] = { g_gpu.tex_hlpq_a.uav };
                            DispatchEotfStage(cmd, g_gpu.st_hl_v, cb_h, srvs_v, 2, uavs_v, 1, smps,
                                              (cb_h.HalfWidth + 15u) / 16u, (cb_h.HalfHeight + 127u) / 128u, 1);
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
                        DispatchEotfStage(cmd, sel_eotf_main_ip(cb_h), cb_h, srvs_ip, 7, uavs_ip, 1, smps,
                                          (cb_h.BufferWidth + 15u) / 16u, (cb_h.BufferHeight + 15u) / 16u, 1);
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
                    } else if (h_norm_fmt == g_gpu.eotf_io.fmt && out_tex.uav.handle != 0) {
                        resource_view replay_src = pe.srv;
                        bool used_copy_in = false;
                        if (replay_src.handle != 0) {
                            EmitSafeBarrier(cmd, ht.res, cur_h_st, resource_usage::shader_resource);
                            cur_h_st = resource_usage::shader_resource;
                        } else if (copy_ht_to_scratch()) {
                            replay_src = g_gpu.eotf_io.src[hl_scratch_slot].srv;
                            used_copy_in = true;
                        }
                        if (replay_src.handle != 0) {
                            const resource_view srvs_m[8] = {
                                replay_src, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_apl_instant.srv,
                                g_gpu.tex_pq_frame_nits.srv, g_gpu.tex_pq_frame_boost.srv,
                                g_gpu.tex_hlpq_a.srv, g_gpu.tex_neural_state.srv
                            };
                            const resource_view uavs_m[1] = { out_tex.uav };
                            DispatchEotfStage(cmd, sel_eotf_main(cb_h), cb_h, srvs_m, 8, uavs_m, 1, smps,
                                              (cb_h.BufferWidth + 15u) / 16u, (cb_h.BufferHeight + 15u) / 16u, 1);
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

            EmitSafeBarriers(cmd, 7, bar_main, u_srv, u_uav);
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
            } else if (is_immediate && queue_for_wait) {
                g_gpu.ts_in_flight[ts_slot] = true;
                g_gpu.ts_fence_token[ts_slot] = 0;
                g_gpu.ts_fence_val[ts_slot] = 0;
                g_gpu.ts_needs_post_signal[ts_slot] = false;
                g_gpu.last_imm_ts_slot = ts_slot;
            }
        }
    }

    return true;
}

bool RunHudAplMeasureOnTarget(command_list *cmd, command_queue *queue_for_wait, device *dev,
                              resource target_res, resource_usage target_state, uint32_t measure_pass) {
    if (!cmd || !IsD3D12Device(dev))
        return false;

    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    if (measure_pass >= 2u) {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        if (!g_gpu.eotf_initialized || !g_gpu.eotf_persistent_ready ||
            !g_gpu.st_hud_apl.pipe.handle || !g_gpu.tex_hud_apl.uav.handle || !g_gpu.tex_apl.srv.handle) {
            g_hud_apl_cleared.store(true, std::memory_order_release);
            g_need_postui_hud_measure.store(false, std::memory_order_release);
            return false;
        }
        if (!tr && queue_for_wait) {
            if (!IsForeignWriterIdleForImmediateLocked(dev, queue_for_wait))
                return false;
        } else if (tr) {
            if (!IsForeignWriterIdleForWorkerLocked(dev))
                return false;
            tr->touched_eotf_gpu_state = true;
        }
        EotfAddonCB cb = {};
        cb.HudMeasurePass = 2u;
        const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };
        EmitSafeBarrier(cmd, g_gpu.tex_apl.res, resource_usage::unordered_access, resource_usage::shader_resource);
        const resource_view srvs[1] = { g_gpu.tex_apl.srv };
        const resource_view uavs[1] = { g_gpu.tex_hud_apl.uav };
        DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb, srvs, 1, uavs, 1, smps, 1, 1, 1);
        EmitSafeBarrierPair(cmd,
            g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access,
            g_gpu.tex_apl.res, resource_usage::shader_resource, resource_usage::unordered_access);
        g_hud_apl_cleared.store(true, std::memory_order_release);
        g_hud_apl_clear_pending.store(false, std::memory_order_release);
        g_need_postui_hud_measure.store(false, std::memory_order_release);
        return true;
    }

    if (!target_res.handle)
        return false;
    const resource_desc tdesc = dev->get_resource_desc(target_res);
    if (tdesc.type != resource_type::texture_2d || !IsSwapchainHdrFormat(tdesc.texture.format))
        return false;

    EotfConfig cfg_snap;
    float eff_rolloff = fo32_runtime::kMonitorDefaultRollOffNits;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        cfg_snap = g_eotf_cfg;
        eff_rolloff = EffectiveEotfRollOffNitsLocked();
    }

    const int eff_mode = ResolveEffectiveEotfInputMode(tdesc.texture.format, cfg_snap.hdr_input_mode);
    if (eff_mode != 0 && eff_mode != 1)
        return false;

    bool is_swapchain_bb = false;
    {
        std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
        is_swapchain_bb = (g_swapchain_backbuffers.find(target_res.handle) != g_swapchain_backbuffers.end());
    }

    std::lock_guard<std::mutex> glock(g_gpu_mutex);
    if (!EnsureEotfPipelinesLocked(dev) || !EnsureEotfPersistentTexturesLocked(dev) ||
        !g_gpu.st_hud_apl.pipe.handle || !g_gpu.tex_hud_apl.uav.handle)
        return false;

    if (!tr && queue_for_wait) {
        if (!IsForeignWriterIdleForImmediateLocked(dev, queue_for_wait))
            return false;
    } else if (tr) {
        if (!IsForeignWriterIdleForWorkerLocked(dev))
            return false;
        tr->touched_eotf_gpu_state = true;
    }

    const EotfAddonCB cb = BuildEotfAddonCB(tdesc.texture.width, tdesc.texture.height,
                                            cfg_snap, eff_rolloff, eff_mode,
                                            fo32_runtime::GetMeasurementClockTenthMs(), 203.0f, 1, measure_pass);
    const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };
    const resource_view direct_srv = GetOrCreateTargetSrvLocked(dev, target_res, tdesc, is_swapchain_bb);

    if (direct_srv.handle != 0) {
        EmitSafeBarrier(cmd, target_res, target_state, resource_usage::shader_resource);
        const resource_view srvs[1] = { direct_srv };
        const resource_view uavs[1] = { g_gpu.tex_hud_apl.uav };
        DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb, srvs, 1, uavs, 1, smps, 1, 1, 1);
        EmitSafeBarrierPair(cmd,
            g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access,
            target_res, resource_usage::shader_resource, target_state);
    } else {
        const format norm_fmt = NormalizeColorViewFormat(tdesc.texture.format);
        if (!g_gpu.hud_measure_copy.valid() ||
            g_gpu.hud_measure_copy.width != tdesc.texture.width ||
            g_gpu.hud_measure_copy.height != tdesc.texture.height ||
            g_gpu.hud_measure_copy.fmt != norm_fmt ||
            !g_gpu.hud_measure_copy.srv.handle) {
            RetireTexLocked(dev, g_gpu.hud_measure_copy, true);
            if (!CreateTex(dev, tdesc.texture.width, tdesc.texture.height, norm_fmt,
                           resource_usage::shader_resource | resource_usage::copy_dest,
                           resource_usage::shader_resource, true, false,
                           g_gpu.hud_measure_copy, "FO32_HudMeasureCopy"))
                return false;
        }
        const resource copy_res[2] = { target_res, g_gpu.hud_measure_copy.res };
        const resource_usage old_u[2] = { target_state, resource_usage::shader_resource };
        const resource_usage mid_u[2] = { resource_usage::copy_source, resource_usage::copy_dest };
        const resource_usage done_u[2] = { target_state, resource_usage::shader_resource };
        EmitSafeBarriers(cmd, 2, copy_res, old_u, mid_u);
        cmd->copy_resource(target_res, g_gpu.hud_measure_copy.res);
        EmitSafeBarriers(cmd, 2, copy_res, mid_u, done_u);
        const resource_view srvs[1] = { g_gpu.hud_measure_copy.srv };
        const resource_view uavs[1] = { g_gpu.tex_hud_apl.uav };
        DispatchEotfStage(cmd, g_gpu.st_hud_apl, cb, srvs, 1, uavs, 1, smps, 1, 1, 1);
        EmitSafeBarrier(cmd, g_gpu.tex_hud_apl.res, resource_usage::unordered_access, resource_usage::unordered_access);
    }

    g_hud_apl_cleared.store(false, std::memory_order_release);
    return true;
}

#endif // WUWA_INCLUDE_EOTF

void OnDestroyResource(device *dev, resource res) {
    if (t_in_addon_dispatch || !res.handle) return;
    if (g_gpu.MayHaveTargetViewFast(res.handle)) {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        bool erased_cache = false;
        auto sit = g_gpu.target_srv_cache.find(res.handle);
        if (sit != g_gpu.target_srv_cache.end()) {
            if (sit->second.handle)
                RetireResourceViewLocked(dev, sit->second, true);
            g_gpu.target_srv_cache.erase(sit);
            erased_cache = true;
        }
        auto uit = g_gpu.target_uav_cache.find(res.handle);
        if (uit != g_gpu.target_uav_cache.end()) {
            if (uit->second.handle)
                RetireResourceViewLocked(dev, uit->second, true);
            g_gpu.target_uav_cache.erase(uit);
            erased_cache = true;
        }
        if (erased_cache)
            g_gpu.RefreshTargetCacheFastLocked();
    }
#if WUWA_INCLUDE_EOTF
    OnDestroyResourceEotfCleanup(res);
#endif
}

#if !WUWA_INCLUDE_EOTF
void SetBloomHookPath(int path_id) {
    g_hook_path_id.store(path_id, std::memory_order_relaxed);
}
#endif

// ============================================================================
// Unified Lock-Free DX12 Command List Tracking & State Restoration
// ============================================================================

inline CmdTrack *GetOrCreateTrack(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device()))
        return nullptr;
    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    if (!tr) {
        tr = cmd->create_private_data<CmdTrack>();
        if (tr)
            tr->tracked_from_reset = false;
    }
    return tr;
}

inline bool PreUIHookActive() {
    const bool need_pre_ui = BloomActive()
#if WUWA_INCLUDE_EOTF
        || (EotfPreUIActive() &&
            !g_det.ring_owns_preui_eotf.load(std::memory_order_acquire) &&
            !g_enhanced_barriers_detected.load(std::memory_order_acquire))
#endif
        ;
    return !t_in_addon_dispatch &&
           !YieldedToUnified() &&
           g_gpu.bb_width.load(std::memory_order_relaxed) != 0 &&
           need_pre_ui &&
           !g_ran_pre_ui_this_frame.load(std::memory_order_relaxed);
}

void OnInitPipeline(device *dev, pipeline_layout layout, uint32_t subobject_count,
                    const pipeline_subobject *subobjects, pipeline pipe) {
    if (t_in_addon_dispatch || !IsPrimaryDevice(dev) || !subobjects || !pipe.handle) return;

    bool is_blended = false;
    bool is_ui_hash = false;
    bool is_output_hash = false;
    bool is_compute = false;
#if WUWA_INCLUDE_EOTF
    bool is_video_hash = false;
#endif
    int ps_idx = -1;
    int blend_idx = -1;
    uint32_t ps_hash = 0;

    for (uint32_t i = 0; i < subobject_count; ++i) {
        if (subobjects[i].type == pipeline_subobject_type::compute_shader && subobjects[i].data) {
            const auto *cs = static_cast<const shader_desc *>(subobjects[i].data);
            if (cs->code && cs->code_size > 0)
                is_compute = true;
        } else if (subobjects[i].type == pipeline_subobject_type::blend_state && subobjects[i].data) {
            blend_idx = static_cast<int>(i);
            const auto *bs = static_cast<const blend_desc *>(subobjects[i].data);
            if (bs->blend_enable[0])
                is_blended = true;
        } else if (subobjects[i].type == pipeline_subobject_type::pixel_shader && subobjects[i].data) {
            const auto *ps = static_cast<const shader_desc *>(subobjects[i].data);
            if (ps->code && ps->code_size > 0) {
                ps_idx = static_cast<int>(i);
                ps_hash = ComputeCRC32(static_cast<const uint8_t *>(ps->code), ps->code_size);
                if (IsKnownWuWaUIHash(ps_hash))
                    is_ui_hash = true;
                if (IsKnownWuWaOutputHash(ps_hash))
                    is_output_hash = true;
#if WUWA_INCLUDE_EOTF
                if (IsKnownWuWaVideoHash(ps_hash))
                    is_video_hash = true;
#endif
            }
        }
    }

    if (is_blended || is_ui_hash || is_output_hash || is_compute
#if WUWA_INCLUDE_EOTF
        || is_video_hash
#endif
        ) {
        std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
        if (is_blended) g_blended_pipelines.insert(pipe.handle);
        if (is_ui_hash) g_ui_hash_pipelines.insert(pipe.handle);
        if (is_output_hash) g_output_hash_pipelines.insert(pipe.handle);
        if (is_compute) g_compute_pipelines.insert(pipe.handle);
#if WUWA_INCLUDE_EOTF
        if (is_video_hash) g_video_hash_pipelines[pipe.handle] = ps_hash;
#endif
        g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
    }

    if (!YieldedToUnified() && layout.handle && ps_idx >= 0) {
        const bool match_live = (ps_hash == kWuWaBloomCombineHashLive);
        const bool match_legacy = (ps_hash == kWuWaBloomCombineHashLegacy);
        if (match_live || match_legacy) {
            const wu_bloom_dxil::BlobView *blobs = match_live
                ? wu_bloom_dxil::kVariantsShift1
                : wu_bloom_dxil::kVariantsShift0;
            const wu_bloom_dxil::BlobView &vanilla_blob = match_live
                ? wu_bloom_dxil::kVanillaShift1
                : wu_bloom_dxil::kVanillaShift0;

            NativeBloomClones entry;
            entry.ps_hash = ps_hash;
            std::vector<pipeline_subobject> cloned(subobjects, subobjects + subobject_count);
            bool all_ok = true;
            {
                ScopedAddonDispatch guard;
                for (int v = 0; v < 4; ++v) {
                    shader_desc ps_override = {};
                    ps_override.code = blobs[v].data;
                    ps_override.code_size = blobs[v].size;
                    cloned[ps_idx].data = &ps_override;
                    cloned[ps_idx].count = 1;
                    if (!dev->create_pipeline(layout, subobject_count, cloned.data(), &entry.variants[v]) || !entry.variants[v].handle) {
                        all_ok = false;
                        break;
                    }
                }

                // Also build constant_color blend-factor clones (0%=Vanilla, 1..4=25..100% Eye-Glare)
                // for zero-cost hardware Bloom Intensity scaling (0%..200%) when RenoDX does not own bloom.
                if (all_ok) {
                    blend_desc scaled_bs = {};
                    if (blend_idx >= 0 && subobjects[blend_idx].data)
                        scaled_bs = *static_cast<const blend_desc *>(subobjects[blend_idx].data);
                    const auto uses_const_factor = [](blend_factor f) {
                        return f == blend_factor::constant_color || f == blend_factor::one_minus_constant_color ||
                               f == blend_factor::constant_alpha || f == blend_factor::one_minus_constant_alpha;
                    };
                    const bool can_scale_overwrite = !scaled_bs.blend_enable[0] && !scaled_bs.logic_op_enable[0];
                    const bool can_scale_additive =
                        scaled_bs.blend_enable[0] &&
                        !scaled_bs.logic_op_enable[0] &&
                        scaled_bs.source_color_blend_factor[0] == blend_factor::one &&
                        scaled_bs.color_blend_op[0] == blend_op::add &&
                        !uses_const_factor(scaled_bs.dest_color_blend_factor[0]) &&
                        !uses_const_factor(scaled_bs.dest_alpha_blend_factor[0]);
                    if (can_scale_overwrite || can_scale_additive) {
                        if (can_scale_overwrite) {
                            scaled_bs.blend_enable[0] = true;
                            scaled_bs.logic_op_enable[0] = false;
                            scaled_bs.source_color_blend_factor[0] = blend_factor::constant_color;
                            scaled_bs.dest_color_blend_factor[0]   = blend_factor::zero;
                            scaled_bs.color_blend_op[0]            = blend_op::add;
                            scaled_bs.source_alpha_blend_factor[0] = blend_factor::constant_color;
                            scaled_bs.dest_alpha_blend_factor[0]   = blend_factor::zero;
                            scaled_bs.alpha_blend_op[0]            = blend_op::add;
                        } else {
                            scaled_bs.source_color_blend_factor[0] = blend_factor::constant_color;
                            if (scaled_bs.alpha_blend_op[0] == blend_op::add &&
                                scaled_bs.source_alpha_blend_factor[0] == blend_factor::one)
                                scaled_bs.source_alpha_blend_factor[0] = blend_factor::constant_color;
                        }
                        std::vector<pipeline_subobject> scaled_cloned(subobjects, subobjects + subobject_count);
                        if (blend_idx >= 0) {
                            scaled_cloned[blend_idx].data = &scaled_bs;
                            scaled_cloned[blend_idx].count = 1;
                        } else {
                            pipeline_subobject bs_sub = {};
                            bs_sub.type = pipeline_subobject_type::blend_state;
                            bs_sub.count = 1;
                            bs_sub.data = &scaled_bs;
                            scaled_cloned.push_back(bs_sub);
                        }
                        bool scaled_ok = true;
                        for (int v = 0; v < 5; ++v) {
                            const wu_bloom_dxil::BlobView &bv = (v == 0) ? vanilla_blob : blobs[v - 1];
                            shader_desc ps_override = {};
                            ps_override.code = bv.data;
                            ps_override.code_size = bv.size;
                            scaled_cloned[ps_idx].data = &ps_override;
                            scaled_cloned[ps_idx].count = 1;
                            if (!dev->create_pipeline(layout, static_cast<uint32_t>(scaled_cloned.size()),
                                                      scaled_cloned.data(), &entry.scaled_variants[v]) ||
                                !entry.scaled_variants[v].handle) {
                                scaled_ok = false;
                                break;
                            }
                        }
                        if (scaled_ok) {
                            entry.supports_blend_scale = true;
                        } else {
                            for (int v = 0; v < 5; ++v) {
                                if (entry.scaled_variants[v].handle) {
                                    dev->destroy_pipeline(entry.scaled_variants[v]);
                                    entry.scaled_variants[v] = { 0 };
                                }
                            }
                        }
                    }
                }
            }

            if (all_ok) {
                {
                    std::unique_lock<std::shared_mutex> nlock(g_native_bloom_mutex);
                    g_native_bloom_psos[pipe.handle] = entry;
                    const uint64_t fast = (g_native_bloom_psos.size() == 1) ? pipe.handle : 1ull;
                    g_native_bloom_fast_handle.store(fast, std::memory_order_release);
                }
                g_native_bloom_last_hash.store(ps_hash, std::memory_order_relaxed);
                g_native_bloom_blend_scale_state.store(entry.supports_blend_scale ? 1 : -1, std::memory_order_release);
            } else {
                for (int v = 0; v < 4; ++v) {
                    if (entry.variants[v].handle)
                        dev->destroy_pipeline(entry.variants[v]);
                }
                for (int v = 0; v < 5; ++v) {
                    if (entry.scaled_variants[v].handle)
                        dev->destroy_pipeline(entry.scaled_variants[v]);
                }
            }
        }
    }
}

void OnDestroyPipeline(device *dev, pipeline pipe) {
    if (!pipe.handle || !IsPrimaryDevice(dev)) return;
    {
        std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
        const bool removed_any =
            (g_blended_pipelines.erase(pipe.handle) > 0) |
            (g_ui_hash_pipelines.erase(pipe.handle) > 0) |
            (g_output_hash_pipelines.erase(pipe.handle) > 0) |
            (g_compute_pipelines.erase(pipe.handle) > 0)
#if WUWA_INCLUDE_EOTF
            | (g_video_hash_pipelines.erase(pipe.handle) > 0)
#endif
            ;
        if (removed_any)
            g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
    }

    NativeBloomClones removed;
    bool had_clone = false;
    bool now_empty = false;
    {
        std::unique_lock<std::shared_mutex> nlock(g_native_bloom_mutex);
        auto it = g_native_bloom_psos.find(pipe.handle);
        if (it != g_native_bloom_psos.end()) {
            removed = it->second;
            g_native_bloom_psos.erase(it);
            had_clone = true;
            now_empty = g_native_bloom_psos.empty();
            const uint64_t fast = now_empty ? 0ull : (g_native_bloom_psos.size() == 1 ? g_native_bloom_psos.begin()->first : 1ull);
            g_native_bloom_fast_handle.store(fast, std::memory_order_release);
        }
    }
    if (now_empty) {
        g_native_bloom_last_hash.store(0, std::memory_order_relaxed);
        g_native_bloom_blend_scale_state.store(0, std::memory_order_release);
        g_native_bloom_used_this_frame.store(false, std::memory_order_relaxed);
        g_native_bloom_used_display.store(false, std::memory_order_relaxed);
    }
    if (had_clone && dev) {
        for (int v = 0; v < 4; ++v) {
            if (removed.variants[v].handle)
                dev->destroy_pipeline(removed.variants[v]);
        }
        for (int v = 0; v < 5; ++v) {
            if (removed.scaled_variants[v].handle)
                dev->destroy_pipeline(removed.scaled_variants[v]);
        }
    }
}

void OnInitCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    if (CmdTrack *tr = cmd->create_private_data<CmdTrack>())
        tr->ResetForReuse(TrackingActive(), g_tracking_epoch.load(std::memory_order_acquire));
}

inline bool IsCmdDirectCached(command_list *cmd, CmdTrack *tr);
void FlushPendingPreUI(command_list *cmd, CmdTrack *tr, resource_usage curr_state, bool allow_restore_rtvs = true);

void OnCloseCommandList(command_list *cmd) {
    if (!cmd || !IsD3D12Device(cmd->get_device())) return;
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>()) {
        // ReShade's close_command_list fires BEFORE _orig->Close(), so flushing any pending
        // Post-Tonemap / deferred Pre-UI work here is 100% D3D12-legal when Tonemapper was the
        // final command recorded on this command list (zero silent drop on split UE4 command lists).
        if (!tr->in_render_pass && (tr->pending_post_tonemap || tr->pending_deferred_preui) &&
            PreUIHookActive() && IsTrackValid(tr) && IsCmdDirectCached(cmd, tr)) {
            FlushPendingPreUI(cmd, tr, resource_usage::render_target, /*allow_restore_rtvs=*/false);
        }
#if WUWA_INCLUDE_EOTF
        tr->closed_exec_seq = g_exec_batch_seq.load(std::memory_order_acquire);
#endif
    }
}

#if WUWA_INCLUDE_EOTF
void ReleaseUnsubmittedTsSlot(CmdTrack *tr) {
    if (!tr || tr->pending_ts_slot < 0) return;
    const int slot = tr->pending_ts_slot;
    tr->pending_ts_slot = -1;
    if (slot < static_cast<int>(GpuState::kTsSlots)) {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        if (g_gpu.ts_in_flight[slot] && g_gpu.ts_fence_val[slot] == 0) {
            g_gpu.ts_in_flight[slot] = false;
            g_gpu.ts_fence_token[slot] = 0;
            g_gpu.ts_fence_val[slot] = 0;
            g_gpu.ts_needs_post_signal[slot] = false;
            UpdateAnyPostSubmitPendingLocked();
        }
    }
}
#endif

void OnResetCommandList(command_list *cmd) {
    if (!cmd) return;
    if (CmdTrack *tr = cmd->get_private_data<CmdTrack>()) {
#if WUWA_INCLUDE_EOTF
        ReleaseUnsubmittedTsSlot(tr);
#endif
        tr->ResetForReuse(TrackingActive(), g_tracking_epoch.load(std::memory_order_acquire));
    }
}

void OnDestroyCommandList(command_list *cmd) {
    if (cmd && IsD3D12Device(cmd->get_device())) {
#if WUWA_INCLUDE_EOTF
        if (CmdTrack *tr = cmd->get_private_data<CmdTrack>())
            ReleaseUnsubmittedTsSlot(tr);
#endif
        cmd->destroy_private_data<CmdTrack>();
    }
}

void InvalidateTablesOutsideRange(uint64_t &mask,
                                  const std::array<descriptor_table, kMaxTrackedTableSlots> &tables,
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

void ReplayTrackedTableRuns(command_list *cmd, shader_stage stage, pipeline_layout layout,
                            uint64_t mask, const std::array<descriptor_table, kMaxTrackedTableSlots> &tables) {
    uint32_t slot = 0;
    while (slot < kMaxTrackedTableSlots) {
        if ((mask & (1ull << slot)) == 0) {
            ++slot;
            continue;
        }
        const uint32_t run_start = slot;
        while (slot < kMaxTrackedTableSlots && (mask & (1ull << slot)) != 0)
            ++slot;
        cmd->bind_descriptor_tables(stage, layout, run_start, slot - run_start, &tables[run_start]);
    }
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

uint64_t GetViewResourceHandleAny(device *dev, resource_view view, CmdTrack *tr = nullptr) {
    if (!view.handle) return 0;
#if WUWA_INCLUDE_EOTF
    return ResolveViewInfo(dev, view, tr).res;
#else
    (void)tr;
    return dev ? dev->get_resource_from_view(view).handle : 0;
#endif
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
                    tr->curr_res0 = { 0 };
                    tr->curr_rtv_fmt = format::unknown;
                    tr->rtv_is_fullres_color = false;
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

void ReplayTrackedRootDescs(command_list *cmd, ID3D12GraphicsCommandList *raw_cl,
                            shader_stage stage, pipeline_layout layout,
                            const std::array<RootDescEntry, kMaxTrackedRootDescs> &arr, uint32_t cnt) {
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
                            const std::array<PushedConstEntry, kMaxTrackedConstEntries> &arr, uint32_t cnt) {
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
    const std::array<descriptor_table, kMaxTrackedTableSlots> &tables,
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

void RestoreGraphicsState(command_list *cmd, const CmdTrack &tr,
                          bool restore_rtvs = true, const D3D12HeapSnapshot *heap_snap = nullptr) {
    auto *raw_cl = cmd ? reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native()) : nullptr;
    device *dev = cmd ? cmd->get_device() : nullptr;

    descriptor_table heap_tables[2] = {};
    uint32_t heap_table_count = 0;
    if (tr.last_view_table.handle != 0)
        heap_tables[heap_table_count++] = tr.last_view_table;
    if (tr.last_sampler_table.handle != 0)
        heap_tables[heap_table_count++] = tr.last_sampler_table;
    RestoreD3D12DescriptorHeaps(cmd, heap_snap, heap_tables, heap_table_count);

    if (tr.gfx_root_layout.handle != 0) {
        const uint64_t safe_gfx_mask = FilterTableMaskForActiveHeaps(dev, tr.gfx_table_mask, tr.gfx_tables, heap_snap);
        if (safe_gfx_mask != 0)
            ReplayTrackedTableRuns(cmd, shader_stage::all_graphics, tr.gfx_root_layout, safe_gfx_mask, tr.gfx_tables);

        ReplayTrackedConstants(cmd, shader_stage::all_graphics, tr.gfx_root_layout, tr.gfx_consts, tr.gfx_const_count);
        ReplayTrackedRootDescs(cmd, raw_cl, shader_stage::all_graphics, tr.gfx_root_layout,
                               tr.gfx_root_descs, tr.gfx_root_desc_count);
    }

    if (tr.comp_root_layout.handle != 0) {
        const uint64_t safe_comp_mask = FilterTableMaskForActiveHeaps(dev, tr.comp_table_mask, tr.comp_tables, heap_snap);
        if (safe_comp_mask != 0)
            ReplayTrackedTableRuns(cmd, shader_stage::all_compute, tr.comp_root_layout, safe_comp_mask, tr.comp_tables);
        else
            cmd->bind_descriptor_tables(shader_stage::all_compute, tr.comp_root_layout, 0, 0, nullptr);

        ReplayTrackedConstants(cmd, shader_stage::all_compute, tr.comp_root_layout, tr.comp_consts, tr.comp_const_count);
        ReplayTrackedRootDescs(cmd, raw_cl, shader_stage::all_compute, tr.comp_root_layout,
                               tr.comp_root_descs, tr.comp_root_desc_count);
    }

    if (tr.last_bound_stage == pipeline_stage::all_compute && tr.comp_pipeline.handle != 0) {
        cmd->bind_pipeline(pipeline_stage::all_compute, tr.comp_pipeline);
    } else if (tr.last_bound_stage == pipeline_stage::all_ray_tracing && tr.rt_pipeline.handle != 0) {
        cmd->bind_pipeline(pipeline_stage::all_ray_tracing, tr.rt_pipeline);
    } else if (tr.gfx_pipeline.handle != 0) {
        cmd->bind_pipeline(pipeline_stage::all_graphics, tr.gfx_pipeline);
    }

    if (restore_rtvs && (tr.curr_rtv_count > 0 || tr.curr_dsv.handle != 0)) {
        uint32_t safe_rtv_count = tr.curr_rtv_count;
        while (safe_rtv_count > 0 && tr.curr_rtvs[safe_rtv_count - 1].handle == 0)
            --safe_rtv_count;
        if (safe_rtv_count > 0 || tr.curr_dsv.handle != 0) {
            cmd->bind_render_targets_and_depth_stencil(safe_rtv_count,
                                                       safe_rtv_count > 0 ? tr.curr_rtvs.data() : nullptr,
                                                       tr.curr_dsv);
        }
    }
}

uint8_t GetPipelineFlagsCached(CmdTrack *tr, pipeline pipe) {
    if (!pipe.handle) return 0;
    const uint64_t pepoch = g_pipe_cache_epoch.load(std::memory_order_acquire);
    const uint32_t slot = static_cast<uint32_t>((pipe.handle ^ (pipe.handle >> 6) ^ (pipe.handle >> 13)) & (CmdTrack::kLocalCacheSlots - 1u));
    if (tr->pipe_cache_epoch == pepoch) {
        if (tr->pipe_cache_key[slot] == pipe.handle)
            return tr->pipe_cache_flags[slot];
    } else {
        tr->pipe_cache_key.fill(0);
        tr->pipe_cache_epoch = pepoch;
    }

    uint8_t f = 0;
    {
        std::shared_lock<std::shared_mutex> lock(g_pipe_mutex);
        if (g_blended_pipelines.find(pipe.handle) != g_blended_pipelines.end()) f |= 1u;
        if (g_ui_hash_pipelines.find(pipe.handle) != g_ui_hash_pipelines.end()) f |= 2u;
        if (g_output_hash_pipelines.find(pipe.handle) != g_output_hash_pipelines.end()) f |= 4u;
        if (g_compute_pipelines.find(pipe.handle) != g_compute_pipelines.end()) f |= 8u;
#if WUWA_INCLUDE_EOTF
        if (g_video_hash_pipelines.find(pipe.handle) != g_video_hash_pipelines.end()) f |= 16u;
#endif
    }
    if (tr->pipe_cache_epoch == g_pipe_cache_epoch.load(std::memory_order_acquire)) {
        tr->pipe_cache_key[slot] = pipe.handle;
        tr->pipe_cache_flags[slot] = f;
    }
    return f;
}

bool ExecutePreUIPasses(command_list *cmd, device *dev, resource target_res, format target_fmt,
                        resource_usage target_state, bool is_confirmed_3d) {
    command_queue *q = g_queue.load(std::memory_order_acquire);
    bool ran_any = false;
    const bool strict_3d = g_strict_3d_only_fast.load(std::memory_order_acquire);
    const bool skip_bloom_for_video =
#if WUWA_INCLUDE_EOTF
        strict_3d && IsPureFullscreenVideoActive();
#else
        false;
#endif
    if (BloomActive() && (!strict_3d || is_confirmed_3d) && !skip_bloom_for_video) {
        if (RunBloomOnTarget(cmd, q, dev, target_res, target_fmt, target_state,
                             /*is_pre_ui=*/true, /*is_renodx_preui_intermediate=*/true)) {
            g_preui_bloom_ran_on_render_thread.store(true, std::memory_order_release);
            g_bloom_ran_since_present.store(true, std::memory_order_release);
            ran_any = true;
        }
    }
#if WUWA_INCLUDE_EOTF
    if (EotfPreUIActive() &&
        !g_det.ring_owns_preui_eotf.load(std::memory_order_acquire) &&
        !g_enhanced_barriers_detected.load(std::memory_order_acquire) &&
        !IsPureFullscreenVideoActive()) {
        const bool claimed_clean = g_shot_ctrl.TryClaimCleanSlotCapture();
        if (RunEotfOnTarget(cmd, q, dev, target_res, target_state, /*is_immediate=*/false, claimed_clean,
                            /*is_before_hud=*/true, /*is_renodx_preui_intermediate=*/true)) {
            if (CmdTrack *tr = cmd ? cmd->get_private_data<CmdTrack>() : nullptr) {
                tr->preui_eotf_ran_on_res = target_res.handle;
            }
            PushPreUiFrameTag(target_res.handle, claimed_clean);
            g_ran_pre_ui_eotf_this_frame.store(true, std::memory_order_release);
            g_fp16_preui_boost_hold_frames.store(2, std::memory_order_release);
            g_gpu.running_preui_eotf.store(true, std::memory_order_release);
            NoteBeforeHudFlightMode(4, "FP16 PreUI fallback");
            ran_any = true;
        } else if (claimed_clean) {
            g_shot_ctrl.ReleaseCleanSlotClaim();
        }
    }
#endif
    return ran_any;
}

void FlushPendingPreUI(command_list *cmd, CmdTrack *tr, resource_usage curr_state, bool allow_restore_rtvs) {
    if (!tr || tr->in_render_pass || (!tr->pending_post_tonemap && !tr->pending_deferred_preui))
        return;

    const bool from_tonemap    = tr->pending_post_tonemap;
    const bool confirmed_3d    = from_tonemap || tr->pending_deferred_confirmed_3d;
    const resource pending_res = from_tonemap ? tr->pending_tonemap_res : tr->pending_deferred_res;
    const format pending_fmt   = from_tonemap ? tr->pending_tonemap_fmt : tr->pending_deferred_fmt;
    const int hook_id          = from_tonemap ? 1 : (tr->pending_deferred_hook_id > 0 ? tr->pending_deferred_hook_id : 2);
    tr->pending_post_tonemap          = false;
    tr->pending_tonemap_res           = { 0 };
    tr->pending_tonemap_fmt           = format::unknown;
    tr->pending_deferred_preui        = false;
    tr->pending_deferred_confirmed_3d = false;
    tr->pending_deferred_res          = { 0 };
    tr->pending_deferred_fmt          = format::unknown;
    tr->pending_deferred_hook_id      = 0;

    device *dev = cmd ? cmd->get_device() : g_primary_device.load(std::memory_order_acquire);
    if (!pending_res.handle || !IsD3D12Device(dev) || !IsD3D12DirectCommandList(cmd) ||
        !IsTrackValid(tr) || YieldedToUnified())
        return;

    if (g_ran_pre_ui_this_frame.exchange(true, std::memory_order_acq_rel))
        return;

    const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
        cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
    ScopedAddonDispatch guard;
    if (ExecutePreUIPasses(cmd, dev, pending_res, pending_fmt, curr_state, confirmed_3d)) {
        const bool can_restore_rtvs = allow_restore_rtvs &&
                                      (((curr_state & resource_usage::render_target) != resource_usage::undefined) ||
                                       (tr->curr_res0.handle != pending_res.handle));
        RestoreGraphicsState(cmd, *tr, can_restore_rtvs, &heap_snap);
        SetBloomHookPath(hook_id);
    } else {
        g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
    }
}

bool TryTriggerExactUIHash(command_list *cmd, CmdTrack *tr) {
    if (!IsTrackValid(tr) || !tr->rtv_is_fullres_color || !tr->curr_res0.handle || !tr->gfx_pipeline.handle)
        return false;
    if ((GetPipelineFlagsCached(tr, tr->gfx_pipeline) & 2u) == 0)
        return false;

    g_saw_ui_this_frame.store(true, std::memory_order_relaxed);
    const bool eotf_preui =
#if WUWA_INCLUDE_EOTF
        EotfPreUIActive();
#else
        false;
#endif
    const bool saw_3d_bloom = g_saw_3d_bloom_this_frame.load(std::memory_order_acquire);
    if (g_strict_3d_only_fast.load(std::memory_order_acquire) && !eotf_preui && !saw_3d_bloom)
        return false;
    if (!PreUIHookActive())
        return false;

    const uint64_t scene_handle = g_frame_scene_res.load(std::memory_order_acquire);
    if (scene_handle == 0 || tr->curr_res0.handle != scene_handle)
        return false;

    // Never emit ResourceBarrier/Dispatch/OMSetRenderTargets inside a D3D12 render pass;
    // defer cleanly until EndRenderPass / post-render-pass barrier / Close.
    if (tr->in_render_pass) {
        tr->pending_deferred_preui        = true;
        tr->pending_deferred_confirmed_3d = saw_3d_bloom;
        tr->pending_deferred_res          = tr->curr_res0;
        tr->pending_deferred_fmt          = tr->curr_rtv_fmt;
        tr->pending_deferred_hook_id      = 2;
        return true;
    }

    if (g_ran_pre_ui_this_frame.exchange(true, std::memory_order_acq_rel))
        return true;

    device *dev = cmd ? cmd->get_device() : g_primary_device.load(std::memory_order_acquire);
    if (IsD3D12Device(dev) && IsD3D12DirectCommandList(cmd)) {
        const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
            cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
        ScopedAddonDispatch guard;
        if (ExecutePreUIPasses(cmd, dev, tr->curr_res0, tr->curr_rtv_fmt, resource_usage::render_target, /*is_confirmed_3d=*/saw_3d_bloom)) {
            RestoreGraphicsState(cmd, *tr, true, &heap_snap);
            SetBloomHookPath(2);
        } else {
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
        }
    } else {
        g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
    }
    return true;
}

void OnBarrier(command_list *cmd, uint32_t count, const resource *resources,
               const resource_usage *old_states, const resource_usage *new_states) {
    if (t_in_addon_dispatch || !cmd || count == 0 || !resources || !new_states) return;
    device *dev = cmd->get_device();
    if (YieldedToUnified() || !IsD3D12Device(dev)) return;

    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    if (!IsCmdDirectCached(cmd, tr))
        return;

    if (tr)
        InvalidateTransitionedRenderTargets(dev, tr, count, resources, new_states);

    if (tr && !tr->in_render_pass && (tr->pending_post_tonemap || tr->pending_deferred_preui) && PreUIHookActive()) {
        const uint64_t target_h = tr->pending_post_tonemap
            ? tr->pending_tonemap_res.handle
            : tr->pending_deferred_res.handle;
        for (uint32_t i = 0; i < count; ++i) {
            if (resources[i].handle == target_h) {
                FlushPendingPreUI(cmd, tr, new_states[i]);
                break;
            }
        }
    }

#if WUWA_INCLUDE_EOTF
    const int eotf_timing = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
    if (!old_states || !EotfActive() || (eotf_timing != 0 && eotf_timing != 2))
        return;
    if (g_enhanced_barriers_detected.load(std::memory_order_acquire))
        return;

    const uint32_t bw  = g_gpu.bb_width.load(std::memory_order_acquire);
    const uint32_t bh  = g_gpu.bb_height.load(std::memory_order_acquire);
    const format   bbf = NormalizeColorViewFormat(static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire)));
    if (bw != 0 && bh != 0 && bbf != format::unknown) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t rh = resources[i].handle;
            if (!rh) continue;
            const resource_usage o = old_states[i];
            const resource_usage n = new_states[i];
            // W2-4: Detect D3D12 Enhanced Barriers (CL7::Barrier NO_ACCESS -> resource_usage::undefined),
            // ignoring legacy ALIASING barriers (undefined -> general) and present states.
            const bool is_enhanced =
                (n == resource_usage::undefined) ||
                (o == resource_usage::undefined && n != resource_usage::general && n != resource_usage::present);
            if (is_enhanced) {
                bool is_fullres_hdr = false;
                {
                    std::shared_lock<std::shared_mutex> rlock(g_res_mutex);
                    auto it = g_fullres_resources.find(rh);
                    if (it != g_fullres_resources.end() &&
                        it->second.width == bw && it->second.height == bh &&
                        IsSwapchainHdrFormat(it->second.fmt))
                        is_fullres_hdr = true;
                }
                if (is_fullres_hdr) {
                    if (!g_enhanced_barriers_detected.exchange(true, std::memory_order_acq_rel)) {
                        {
                            std::lock_guard<std::mutex> dlock(g_det.mutex);
                            g_det.ResetAllLocked();
                            g_det.allow_standard_fallback = true;
                        }
                        g_gpu.running_prefg.store(false, std::memory_order_release);
                        g_gpu.running_preui_eotf.store(false, std::memory_order_release);
                        {
                            std::lock_guard<std::mutex> glock(g_gpu_mutex);
                            g_gpu.status_note = "Enhanced Barriers detected - using safe Standard mode";
                        }
                        RecordEotfFlightEvent("Enhanced Barriers detected -> safe Standard fallback");
                        reshade::log::message(reshade::log::level::info,
                            "WuWa_GlareBloom_EOTF: D3D12 Enhanced Barriers detected; switching to safe Standard Present mode.");
                    }
                    return;
                }
            }
            // W2-1: Intra-CL compute UAV write directly to real DXGI swapchain backbuffer.
            if (tr && tr->transitioned_fullres_count > 0 &&
                !g_det.has_locked_ring.load(std::memory_order_acquire) &&
                o != n && ((n & resource_usage::unordered_access) != resource_usage::undefined)) {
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

    const bool track_prefg_copies = (eotf_timing == 0) ||
        (eotf_timing == 2 && g_det.any_slot_video_mode_fast.load(std::memory_order_acquire));
    if (track_prefg_copies) {
        g_det.TrackWriteStateBarriers(count, resources, old_states, new_states,
                                      IsEotfDiagLogActive(), "WuWa_GlareBloom_EOTF");
        g_det.UpdateDerivedBarriers(count, resources, old_states, new_states,
                                    [tr](uint64_t root_rh) { return tr && tr->IsRtvBound(root_rh); });
    }

    if (!IsTrackValid(tr) || tr->in_render_pass)
        return;

    if (bw == 0 || bh == 0 || bbf == format::unknown) return;

    auto restore_after_barrier_dispatch = [&](resource_usage n, uint64_t rh, const D3D12HeapSnapshot &heap_snap) {
        if (IsTrackValid(tr)) {
            const bool can_restore_rtvs = (n != resource_usage::present) &&
                                          ((n & resource_usage::render_target) != resource_usage::undefined);
            bool target_was_bound_rtv = false;
            if (!can_restore_rtvs && tr->curr_rtv_count > 0) {
                for (uint32_t r = 0; r < tr->curr_rtv_count; ++r) {
                    if (tr->curr_rtv_res[r] == rh) {
                        target_was_bound_rtv = true;
                        break;
                    }
                }
            }
            RestoreGraphicsState(cmd, *tr, !target_was_bound_rtv, &heap_snap);
        }
    };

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

        enum class BarrierAction {
            None,
            PreFgFinalBoost,
            PreFgPreUiBloomOnly,
            BeforeHudPreUiBoost,
            BeforeHud2dMenuBoost,
            BeforeHudPostUiMeasure
        };
        BarrierAction action = BarrierAction::None;
        const bool diag_on = IsEotfDiagLogActive();
        bool diag_skip_boosted = false;
        bool diag_skip_non_rtv = false;
        bool diag_wait_final = false;
        bool diag_video_boost = false;
        bool postui_capture_clean_slot = false;
        bool evicted_clean_shot = false;
        bool prev_boosted_this_native = false;
        bool prev_last_boost_was_fullframe = false;
        uint32_t diag_h_idx = 0;
        uint32_t diag_h_target = 1;
        uint64_t diag_slot_gen = 0;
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
                    const bool live_3d_this_frame =
                        (tr && tr->saw_3d_output) ||
                        g_saw_3d_output_this_frame.load(std::memory_order_acquire);
                    const bool vid_active =
                        (eotf_timing == 2) &&
                        IsPureFullscreenVideoActive() &&
                        !live_3d_this_frame;
                    const bool vid_decoded = vid_active && g_saw_video_decode_this_frame.load(std::memory_order_acquire);
                    auto &slot = g_det.BeginOrAdvanceRingSlotLocked(rh, vid_active, diag_promoted_n, vid_decoded);
                    evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
                    diag_h_idx = slot.handoff_idx;
                    diag_h_target = g_det.EffectiveSlotTargetLocked(slot);
                    diag_slot_gen = slot.slot_gen;

                    const bool already_boosted =
                        slot.boosted ||
                        (g_det.boosted_resources.find(rh) != g_det.boosted_resources.end());
                    const bool gate_ok = g_det.locked_ring_rtv_only
                        ? !already_boosted
                        : (!g_det.boosted_this_native_frame && !already_boosted);

                    const bool before_hud_video = (eotf_timing == 2) && slot.video_mode && (diag_h_target >= 2u);
                    if (eotf_timing == 2 && !before_hud_video) {
                        if (diag_h_idx == 1u && gate_ok) {
                            prev_boosted_this_native = g_det.boosted_this_native_frame;
                            prev_last_boost_was_fullframe = g_det.last_boost_was_fullframe;
                            slot.boosted = true;
                            g_det.boosted_this_native_frame = true;
                            g_det.last_boost_was_fullframe = (diag_h_target < 2u);
                            g_det.boosted_resources[rh] = g_det.present_seq;
                            g_det.RefreshBoostedFastLocked();
                            action = (diag_h_target >= 2u)
                                ? BarrierAction::BeforeHudPreUiBoost
                                : BarrierAction::BeforeHud2dMenuBoost;
                        } else if (diag_h_target >= 2u && diag_h_idx >= diag_h_target) {
                            action = BarrierAction::BeforeHudPostUiMeasure;
                            if (slot.clean_for_screenshot) {
                                postui_capture_clean_slot = true;
                                slot.clean_for_screenshot = false;
                            }
                        }
                    } else {
                        if (gate_ok && diag_h_idx >= diag_h_target) {
                            prev_boosted_this_native = g_det.boosted_this_native_frame;
                            prev_last_boost_was_fullframe = g_det.last_boost_was_fullframe;
                            slot.boosted = true;
                            g_det.boosted_this_native_frame = true;
                            g_det.last_boost_was_fullframe = true;
                            g_det.boosted_resources[rh] = g_det.present_seq;
                            action = BarrierAction::PreFgFinalBoost;
                            diag_video_boost = before_hud_video;
                            diag_pruned_consumed = g_det.CollectHudlessReplaysLocked(
                                rh, cmd, diag_h_idx, slot.last_handoff_epoch, diag_on, hudless_replays, pruned_leaves);
                            g_det.RefreshBoostedFastLocked();
                        } else if (gate_ok && diag_h_idx == 1u && diag_h_target >= 2u && BloomActive()) {
                            // Automatic (0) or Before-HUD video-over-3D: run Pre-UI Extra HDR Glow on the
                            // confirmed 3D Handoff 1/N buffer BEFORE HUD (hash-independent, zero HUD bleed,
                            // and Streamline's subsequent HUDless copy automatically inherits the Pre-UI glow).
                            action = BarrierAction::PreFgPreUiBloomOnly;
                            diag_wait_final = diag_on;
                        } else if (gate_ok && diag_h_idx < diag_h_target) {
                            diag_wait_final = diag_on;
                        } else if (already_boosted) {
                            diag_skip_boosted = diag_on;
                        }
                    }
                }
            }
        }
        if (evicted_clean_shot)
            g_shot_ctrl.ReleaseCleanSlotClaim();

        if (diag_promoted_n != 0) {
            RecordEotfFlightEvent("Learned handoffs_per_frame=%u (timing=%d)", diag_promoted_n, eotf_timing);
        }
        if (diag_on && diag_promoted_n != 0) {
            char msg[192] = {};
            std::snprintf(msg, sizeof(msg),
                "WuWa_GlareBloom_EOTF [diag]: Learned multi-handoff count=%u per native frame",
                diag_promoted_n);
            reshade::log::message(reshade::log::level::info, msg);
        }

        if (diag_skip_non_rtv || diag_skip_boosted || diag_wait_final) {
            char msg[192] = {};
            if (diag_wait_final) {
                std::snprintf(msg, sizeof(msg),
                    "WuWa_GlareBloom_EOTF [diag]: Waiting for final Post-UI handoff res=0x%llX old=0x%X new=0x%X (%u/%u)",
                    static_cast<unsigned long long>(rh),
                    static_cast<unsigned int>(o),
                    static_cast<unsigned int>(n),
                    diag_h_idx, diag_h_target);
            } else {
                std::snprintf(msg, sizeof(msg),
                    "WuWa_GlareBloom_EOTF [diag]: Skipped barrier res=0x%llX old=0x%X new=0x%X reason=%s",
                    static_cast<unsigned long long>(rh),
                    static_cast<unsigned int>(o),
                    static_cast<unsigned int>(n),
                    diag_skip_boosted ? "already_boosted" : "non_rtv_handoff");
            }
            reshade::log::message(reshade::log::level::info, msg);
        }

        auto reset_render_thread_bloom_frame_state = [&]() {
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
            g_preui_bloom_ran_on_render_thread.store(false, std::memory_order_release);
            g_saw_3d_bloom_this_frame.store(false, std::memory_order_release);
            g_saw_ui_this_frame.store(false, std::memory_order_release);
            g_frame_scene_res.store(0, std::memory_order_release);
        };

        // Hash-independent, deadlock-free Stage 2 Extra HDR Glow on the verified Pre-FG/Pre-UI ring.
        // Deduplicates strictly on the Render thread via g_preui_bloom_ran_on_render_thread (Path 1/2/3)
        // and g_last_bloom_ring_slot_gen (Handoff 1/N vs N/N), immune to RenoDX Tonemapper hash updates,
        // Render-vs-Present pipelining, DLSS FG 2x-6x races, and UMG over-3D video widgets.
        auto maybe_run_ring_bloom = [&](command_queue *q, bool is_before_hud_stage,
                                        bool is_2d_or_single_handoff,
                                        const std::vector<DerivedReplayTarget> *replays) -> bool {
            if (diag_slot_gen != 0 &&
                diag_slot_gen == g_last_bloom_ring_slot_gen.load(std::memory_order_acquire))
                return false;
            const bool path1_ran = g_preui_bloom_ran_on_render_thread.exchange(false, std::memory_order_acq_rel);
            if (path1_ran) {
                if (diag_slot_gen != 0)
                    g_last_bloom_ring_slot_gen.store(diag_slot_gen, std::memory_order_release);
                return false;
            }
            if (!BloomActive())
                return false;
            const bool strict_3d = g_strict_3d_only_fast.load(std::memory_order_acquire);
            if (strict_3d && (is_2d_or_single_handoff || IsPureFullscreenVideoActive())) {
                if (diag_slot_gen != 0)
                    g_last_bloom_ring_slot_gen.store(diag_slot_gen, std::memory_order_release);
                SetBloomHookPath(5);
                return false;
            }
            if (RunBloomOnTarget(cmd, q, dev, resources[i], res_norm_fmt, n,
                                 /*is_pre_ui=*/is_before_hud_stage, /*is_renodx_preui_intermediate=*/false)) {
                if (diag_slot_gen != 0)
                    g_last_bloom_ring_slot_gen.store(diag_slot_gen, std::memory_order_release);
                g_ran_pre_ui_this_frame.store(true, std::memory_order_release);
                g_ran_prefg_bloom_this_frame.store(true, std::memory_order_release);
                SetBloomHookPath(is_before_hud_stage ? 6 : 7);
                if (replays && !replays->empty()) {
                    for (size_t ri = 0; ri < replays->size(); ++ri) {
                        const auto &hl = (*replays)[ri];
                        if (!hl.res.handle || hl.res.handle == rh) continue;
                        bool dup = false;
                        for (size_t pj = 0; pj < ri; ++pj) {
                            if ((*replays)[pj].res.handle == hl.res.handle) { dup = true; break; }
                        }
                        if (!dup)
                            RunBloomOnTarget(cmd, q, dev, hl.res, format::unknown, hl.state,
                                             /*is_pre_ui=*/false, /*is_renodx_preui_intermediate=*/false);
                    }
                }
                return true;
            }
            return false;
        };

        if (action == BarrierAction::PreFgPreUiBloomOnly) {
            const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
                cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
            ScopedAddonDispatch guard;
            command_queue *q = g_queue.load(std::memory_order_acquire);
            if (maybe_run_ring_bloom(q, /*is_before_hud_stage=*/true, /*is_2d_or_single_handoff=*/false, nullptr))
                restore_after_barrier_dispatch(n, rh, heap_snap);
            continue;
        }

        if (action == BarrierAction::BeforeHudPreUiBoost || action == BarrierAction::BeforeHud2dMenuBoost) {
            const bool is_2d_menu = (action == BarrierAction::BeforeHud2dMenuBoost);
            if (!EotfActive()) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    auto sit = g_det.ring_slots.find(rh);
                    if (sit != g_det.ring_slots.end()) sit->second.boosted = false;
                    g_det.boosted_this_native_frame = prev_boosted_this_native;
                    g_det.last_boost_was_fullframe = prev_last_boost_was_fullframe;
                    g_det.boosted_resources.erase(rh);
                    g_det.RefreshBoostedFastLocked();
                }
                g_gpu.running_preui_eotf.store(false, std::memory_order_release);
                if (is_2d_menu)
                    reset_render_thread_bloom_frame_state();
                continue;
            }
            // Guard against 1-frame startup/re-lock, 2D->3D transition, or live 1/1 FP16_PreUI
            // coverage (e.g., 60 FPS Main Screen where Streamline allocates a 3-buffer 1/1 proxy
            // ring while ring_owns_preui_eotf is false and ExecutePreUIPasses owns 3D EOTF Boost).
            const bool same_cl_fp16 = (tr && tr->preui_eotf_ran_on_res != 0);
            const bool hold_fp16 = same_cl_fp16
                ? (g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release), true)
                : (g_fp16_preui_boost_hold_frames.exchange(0, std::memory_order_acq_rel) > 0);
            if (same_cl_fp16 || hold_fp16) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    // Keep the live ring heartbeat alive (FP16_PreUI already boosted this frame
                    // upstream; never let presents_without_prefg count to 48 and thrash-unlock/relock
                    // a live 1/1 proxy ring). Keep slot.boosted & boosted_resources armed so
                    // AdvanceOnPresentLocked retires this slot cleanly and blocks duplicate boosts.
                    g_det.presents_without_prefg = 0;
                    g_det.native_eofs_without_prefg = 0;
                    g_det.last_prefg_boost_ms = GetEotfSteadyNowMs();
                    g_det.allow_standard_fallback = false;
                    g_det.last_boost_was_fullframe = false;
                }
                g_preui_bloom_ran_on_render_thread.store(false, std::memory_order_release);
                g_ran_pre_ui_eotf_this_frame.store(true, std::memory_order_release);
                g_gpu.running_preui_eotf.store(true, std::memory_order_release);
                if (diag_on) {
                    char msg[192] = {};
                    std::snprintf(msg, sizeof(msg),
                        "WuWa_GlareBloom_EOTF [diag]: Ring handoff %u/%u covered by FP16_PreUI res=0x%llX (same_cl=%d)",
                        diag_h_idx, diag_h_target,
                        static_cast<unsigned long long>(rh),
                        same_cl_fp16 ? 1 : 0);
                    reshade::log::message(reshade::log::level::info, msg);
                }
                if (is_2d_menu)
                    reset_render_thread_bloom_frame_state();
                continue;
            }
            const bool claimed_clean = g_shot_ctrl.TryClaimCleanSlotCapture();
            const bool capture_only = is_2d_menu
                ? (claimed_clean && g_shot_ctrl.IsImmediateFallback())
                : claimed_clean;
            const bool force_clean_copy = is_2d_menu && claimed_clean;
            const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
                cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
            ScopedAddonDispatch guard;
            command_queue *q = g_queue.load(std::memory_order_acquire);
            const bool ran_bloom = maybe_run_ring_bloom(q, /*is_before_hud_stage=*/!is_2d_menu,
                                                        /*is_2d_or_single_handoff=*/is_2d_menu, nullptr);
            const bool ran_eotf = RunEotfOnTarget(cmd, q, dev, resources[i], n,
                                /*is_immediate=*/false, capture_only,
                                /*is_before_hud=*/!is_2d_menu, /*is_renodx_preui_intermediate=*/false,
                                nullptr, nullptr, force_clean_copy);
            if (ran_eotf) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    g_det.presents_without_prefg = 0;
                    g_det.native_eofs_without_prefg = 0;
                    g_det.last_prefg_boost_ms = GetEotfSteadyNowMs();
                    g_det.allow_standard_fallback = false;
                    if (!is_2d_menu) {
                        auto sit = g_det.ring_slots.find(rh);
                        if (sit != g_det.ring_slots.end())
                            sit->second.clean_for_screenshot = claimed_clean;
                    }
                }
                if (is_2d_menu) {
                    g_need_postui_hud_measure.store(false, std::memory_order_release);
                    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                        RunHudAplMeasureOnTarget(cmd, q, dev, resources[i], n, 2u);
                }
                restore_after_barrier_dispatch(n, rh, heap_snap);
                g_ran_pre_ui_eotf_this_frame.store(true, std::memory_order_release);
                g_gpu.running_preui_eotf.store(true, std::memory_order_release);
                g_gpu.running_prefg.store(false, std::memory_order_release);
                NoteBeforeHudFlightMode(is_2d_menu ? 1 : 0, is_2d_menu ? "1/1 2D menu" : "1/N 3D PreUI");
                if (diag_on) {
                    char msg[224] = {};
                    std::snprintf(msg, sizeof(msg),
                        is_2d_menu
                            ? "WuWa_GlareBloom_EOTF [diag]: Triggered Before-HUD 2D menu boost res=0x%llX old=0x%X new=0x%X handoff=%u/%u capture_only=%d"
                            : "WuWa_GlareBloom_EOTF [diag]: Triggered Before-HUD 3D boost res=0x%llX old=0x%X new=0x%X handoff=%u/%u capture_only=%d",
                        static_cast<unsigned long long>(rh),
                        static_cast<unsigned int>(o),
                        static_cast<unsigned int>(n),
                        diag_h_idx, diag_h_target,
                        capture_only ? 1 : 0);
                    reshade::log::message(reshade::log::level::info, msg);
                }
            } else {
                if (claimed_clean)
                    g_shot_ctrl.ReleaseCleanSlotClaim();
                if (ran_bloom)
                    restore_after_barrier_dispatch(n, rh, heap_snap);
                std::lock_guard<std::mutex> dlock(g_det.mutex);
                auto sit = g_det.ring_slots.find(rh);
                if (sit != g_det.ring_slots.end()) {
                    sit->second.boosted = false;
                    sit->second.clean_for_screenshot = false;
                }
                g_det.boosted_this_native_frame = prev_boosted_this_native;
                g_det.last_boost_was_fullframe = prev_last_boost_was_fullframe;
                g_det.boosted_resources.erase(rh);
                g_det.RefreshBoostedFastLocked();
            }
            if (is_2d_menu)
                reset_render_thread_bloom_frame_state();
            continue;
        }

        if (action == BarrierAction::BeforeHudPostUiMeasure) {
            if (EotfActive()) {
                const bool capture_clean_postui =
                    postui_capture_clean_slot && g_shot_ctrl.IsCaptureActive();
                if (capture_clean_postui) {
                    ScopedAddonDispatch guard;
                    command_queue *q = g_queue.load(std::memory_order_acquire);
                    if (RunEotfOnTarget(cmd, q, dev, resources[i], n,
                                        /*is_immediate=*/false, /*capture_only=*/true,
                                        /*is_before_hud=*/false, /*is_renodx_preui_intermediate=*/false,
                                        nullptr, nullptr, /*force_clean_copy=*/true)) {
                        if (diag_on) {
                            char msg[192] = {};
                            std::snprintf(msg, sizeof(msg),
                                "WuWa_GlareBloom_EOTF [diag]: Captured clean Before-HUD Post-UI screenshot res=0x%llX handoff=%u/%u",
                                static_cast<unsigned long long>(rh),
                                diag_h_idx, diag_h_target);
                            reshade::log::message(reshade::log::level::info, msg);
                        }
                    } else {
                        g_shot_ctrl.ReleaseCleanSlotClaim();
                    }
                } else if (g_need_postui_hud_measure.exchange(false, std::memory_order_acq_rel)) {
                    const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
                        cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
                    ScopedAddonDispatch guard;
                    if (RunHudAplMeasureOnTarget(cmd, g_queue.load(std::memory_order_acquire), dev, resources[i], n, 1u)) {
                        restore_after_barrier_dispatch(n, rh, heap_snap);
                        if (diag_on) {
                            char msg[192] = {};
                            std::snprintf(msg, sizeof(msg),
                                "WuWa_GlareBloom_EOTF [diag]: Measured Post-UI HUD APL delta res=0x%llX handoff=%u/%u",
                                static_cast<unsigned long long>(rh),
                                diag_h_idx, diag_h_target);
                            reshade::log::message(reshade::log::level::info, msg);
                        }
                    }
                }
            }
            reset_render_thread_bloom_frame_state();
            continue;
        }

        if (action == BarrierAction::PreFgFinalBoost) {
            if (!EotfActive()) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    auto sit = g_det.ring_slots.find(rh);
                    if (sit != g_det.ring_slots.end()) sit->second.boosted = false;
                    g_det.boosted_this_native_frame = prev_boosted_this_native;
                    g_det.last_boost_was_fullframe = prev_last_boost_was_fullframe;
                    g_det.boosted_resources.erase(rh);
                    for (const auto &hl : hudless_replays)
                        g_det.boosted_resources.erase(hl.res.handle);
                    g_det.RefreshBoostedFastLocked();
                }
                g_gpu.running_prefg.store(false, std::memory_order_release);
                if (diag_video_boost)
                    g_gpu.running_preui_eotf.store(false, std::memory_order_release);
                reset_render_thread_bloom_frame_state();
                continue;
            }
            const bool claimed_clean = g_shot_ctrl.TryClaimCleanSlotCapture();
            const bool capture_only = claimed_clean && g_shot_ctrl.IsImmediateFallback();
            const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
                cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
            ScopedAddonDispatch guard;
            HudlessReplayStats hl_stats{};
            hl_stats.pruned_consumed = diag_pruned_consumed;
            command_queue *q = g_queue.load(std::memory_order_acquire);
            const bool ran_bloom = maybe_run_ring_bloom(q, /*is_before_hud_stage=*/false,
                                                        /*is_2d_or_single_handoff=*/(diag_h_target < 2u),
                                                        hudless_replays.empty() ? nullptr : &hudless_replays);
            const bool ran_eotf = RunEotfOnTarget(cmd, q, dev, resources[i], n,
                                /*is_immediate=*/false, capture_only,
                                /*is_before_hud=*/false, /*is_renodx_preui_intermediate=*/false,
                                hudless_replays.empty() ? nullptr : &hudless_replays,
                                diag_on ? &hl_stats : nullptr,
                                /*force_clean_copy=*/claimed_clean);
            if (ran_eotf) {
                {
                    std::lock_guard<std::mutex> dlock(g_det.mutex);
                    g_det.presents_without_prefg = 0;
                    g_det.native_eofs_without_prefg = 0;
                    g_det.last_prefg_boost_ms = GetEotfSteadyNowMs();
                    g_det.allow_standard_fallback = false;
                }
                if (diag_video_boost) {
                    g_need_postui_hud_measure.store(false, std::memory_order_release);
                    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                        RunHudAplMeasureOnTarget(cmd, q, dev, resources[i], n, 2u);
                    restore_after_barrier_dispatch(n, rh, heap_snap);
                    g_ran_pre_ui_eotf_this_frame.store(true, std::memory_order_release);
                    g_gpu.running_preui_eotf.store(true, std::memory_order_release);
                    g_gpu.running_prefg.store(false, std::memory_order_release);
                    NoteBeforeHudFlightMode(2, "Video Post-UI");
                } else {
                    restore_after_barrier_dispatch(n, rh, heap_snap);
                    g_gpu.running_prefg.store(true, std::memory_order_release);
                }
                if (diag_on) {
                    char msg[320] = {};
                    std::snprintf(msg, sizeof(msg),
                        diag_video_boost
                            ? "WuWa_GlareBloom_EOTF [diag]: Triggered Before-HUD Video Post-UI boost res=0x%llX old=0x%X new=0x%X handoff=%u/%u hudless_replays=%zu (uav=%u srv_out=%u copy_in=%u dma=%u bilat=%u pruned=%u) main_uav=%d capture_only=%d"
                            : "WuWa_GlareBloom_EOTF [diag]: Triggered Pre-FG boost res=0x%llX old=0x%X new=0x%X handoff=%u/%u hudless_replays=%zu (uav=%u srv_out=%u copy_in=%u dma=%u bilat=%u pruned=%u) main_uav=%d capture_only=%d",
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
                            "WuWa_GlareBloom_EOTF [diag]:   HUDless leaf[%u]: res=0x%llX fmt=%u usage=0x%X state=0x%X first=0x%X bar=%u full=%u snap=0x%llX uav=%u srv=%u path=%s",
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
                            "WuWa_GlareBloom_EOTF [diag]:   HUDless leaf[pruned]: res=0x%llX state=0x%X first=0x%X bar=%u full=%u snap=0x%llX reason=%s",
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
                if (ran_bloom)
                    restore_after_barrier_dispatch(n, rh, heap_snap);
                std::lock_guard<std::mutex> dlock(g_det.mutex);
                auto sit = g_det.ring_slots.find(rh);
                if (sit != g_det.ring_slots.end()) sit->second.boosted = false;
                g_det.boosted_this_native_frame = prev_boosted_this_native;
                g_det.last_boost_was_fullframe = prev_last_boost_was_fullframe;
                g_det.boosted_resources.erase(rh);
                for (const auto &hl : hudless_replays)
                    g_det.boosted_resources.erase(hl.res.handle);
                g_det.RefreshBoostedFastLocked();
            }
            reset_render_thread_bloom_frame_state();
            continue;
        }
    }
#else
    (void)old_states;
#endif
}

void OnBindRenderTargets(command_list *cmd, uint32_t count, const resource_view *rtvs, resource_view dsv) {
    if (!cmd || !TrackingActive()) return;
    device *dev = cmd->get_device();
    if (!IsD3D12Device(dev)) return;

    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    tr->curr_rtv_count = 0;
    tr->curr_dsv = dsv;
    tr->curr_dsv_res = (dsv.handle != 0) ? GetViewResourceHandleAny(dev, dsv, tr) : 0ull;
    tr->curr_res0 = { 0 };
    tr->curr_rtv_fmt = format::unknown;
    tr->rtv_is_fullres_color = false;

    const bool pre_ui_active = PreUIHookActive();

    if (count > 0 && rtvs) {
        uint32_t n = (std::min)(count, kMaxTrackedRTVs);
        for (uint32_t i = 0; i < n; ++i) {
            tr->curr_rtvs[i] = rtvs[i];
#if WUWA_INCLUDE_EOTF
            if (rtvs[i].handle != 0) {
                const CachedViewInfo vi = ResolveViewInfo(dev, rtvs[i], tr);
                tr->curr_rtv_res[i] = vi.res;
                if (vi.is_hdr_2d && !EotfPausedForStandalone())
                    RecordFullResRtvDraw(tr, vi.res);
            } else {
                tr->curr_rtv_res[i] = 0;
            }
#else
            tr->curr_rtv_res[i] = (rtvs[i].handle != 0) ? GetViewResourceHandleAny(dev, rtvs[i], tr) : 0ull;
#endif
        }
        // Trim trailing {0} null RTV handles (e.g. ClearState() passing 8 null RTVs),
        // and clamp to contiguous non-null prefix so OMSetRenderTargets never sees .ptr == 0.
        while (n > 0 && tr->curr_rtvs[n - 1].handle == 0)
            --n;
        uint32_t valid_n = 0;
        while (valid_n < n && tr->curr_rtvs[valid_n].handle != 0)
            ++valid_n;
        tr->curr_rtv_count = valid_n;
#if WUWA_INCLUDE_EOTF
        if (tr->curr_rtv_count > 0 && tr->curr_rtv_res[0] != 0)
            RecordPreUiBoundSwapchainBackbuffer(tr, tr->curr_rtv_res[0]);
#endif

        if (pre_ui_active && tr->curr_rtv_count > 0 && tr->curr_rtvs[0].handle) {
            const resource res{ tr->curr_rtv_res[0] ? tr->curr_rtv_res[0] : dev->get_resource_from_view(tr->curr_rtvs[0]).handle };
            if (res.handle) {
                resource_desc rdesc = dev->get_resource_desc(res);
                if (rdesc.texture.width == g_gpu.bb_width.load(std::memory_order_relaxed) &&
                    rdesc.texture.height == g_gpu.bb_height.load(std::memory_order_relaxed)) {
                    resource_view_desc vdesc = dev->get_resource_view_desc(tr->curr_rtvs[0]);
                    format fmt = NormalizeColorViewFormat(vdesc.format != format::unknown ? vdesc.format : rdesc.texture.format);
                    const bool is_hdr_rt = (fmt == format::r16g16b16a16_float || fmt == format::r10g10b10a2_unorm);
                    const bool is_sdr_rt = (tr->curr_rtv_count == 1 && BloomActive() &&
                                            !g_gpu.bb_is_hdr.load(std::memory_order_acquire) && IsSdrColorFormat(fmt));
                    if (is_hdr_rt || is_sdr_rt) {
                        tr->curr_res0 = res;
                        tr->curr_rtv_fmt = fmt;
                        tr->rtv_is_fullres_color = true;
                    }
                }
            }
        }
    }

    if (!pre_ui_active || !IsTrackValid(tr) || tr->in_render_pass)
        return;

    if (tr->pending_post_tonemap || tr->pending_deferred_preui) {
        FlushPendingPreUI(cmd, tr, resource_usage::render_target);
        return;
    }

    if (tr->rtv_is_fullres_color)
        TryTriggerExactUIHash(cmd, tr);
}

bool OnBeginRenderPass(command_list *cmd, uint32_t count, const render_pass_render_target_desc *rts,
                       const render_pass_depth_stencil_desc *ds, render_pass_flags) {
    if (!cmd || t_in_addon_dispatch || !IsD3D12Device(cmd->get_device()))
        return false;
    if (!TrackingActive()) {
        if (CmdTrack *tr = cmd->get_private_data<CmdTrack>())
            tr->in_render_pass = true;
        return false;
    }
    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return false;

    // addon_event::begin_render_pass fires BEFORE _orig->BeginRenderPass(); flush any deferred Pre-UI
    // compute work legally outside the new render pass before marking in_render_pass = true.
    if (!tr->in_render_pass && IsTrackValid(tr) &&
        (tr->pending_post_tonemap || tr->pending_deferred_preui) && PreUIHookActive()) {
        FlushPendingPreUI(cmd, tr, resource_usage::render_target, /*allow_restore_rtvs=*/false);
    }

    tr->in_render_pass = true;
    device *dev = cmd->get_device();
    tr->curr_rtv_count = 0;
    tr->curr_res0 = { 0 };
    tr->curr_rtv_fmt = format::unknown;
    tr->rtv_is_fullres_color = false;
    uint32_t n = rts ? (std::min)(count, kMaxTrackedRTVs) : 0u;
    for (uint32_t i = 0; i < n; ++i) {
        tr->curr_rtvs[i] = rts[i].view;
#if WUWA_INCLUDE_EOTF
        if (rts[i].view.handle != 0) {
            const CachedViewInfo vi = ResolveViewInfo(dev, rts[i].view, tr);
            tr->curr_rtv_res[i] = vi.res;
            if (vi.is_hdr_2d && !EotfPausedForStandalone())
                RecordFullResRtvDraw(tr, vi.res);
        } else {
            tr->curr_rtv_res[i] = 0;
        }
#else
        tr->curr_rtv_res[i] = (rts[i].view.handle != 0) ? GetViewResourceHandleAny(dev, rts[i].view, tr) : 0ull;
#endif
    }
    while (n > 0 && tr->curr_rtvs[n - 1].handle == 0)
        --n;
    uint32_t valid_n = 0;
    while (valid_n < n && tr->curr_rtvs[valid_n].handle != 0)
        ++valid_n;
    tr->curr_rtv_count = valid_n;
#if WUWA_INCLUDE_EOTF
    if (tr->curr_rtv_count > 0 && tr->curr_rtv_res[0] != 0)
        RecordPreUiBoundSwapchainBackbuffer(tr, tr->curr_rtv_res[0]);
#endif
    tr->curr_dsv = (ds && ds->view.handle) ? ds->view : resource_view{ 0 };
    tr->curr_dsv_res = (tr->curr_dsv.handle != 0) ? GetViewResourceHandleAny(dev, tr->curr_dsv, tr) : 0ull;
    if (PreUIHookActive() && tr->curr_rtv_count > 0 && tr->curr_rtvs[0].handle) {
        const resource res{ tr->curr_rtv_res[0] ? tr->curr_rtv_res[0] : dev->get_resource_from_view(tr->curr_rtvs[0]).handle };
        if (res.handle) {
            resource_desc rdesc = dev->get_resource_desc(res);
            if (rdesc.texture.width == g_gpu.bb_width.load(std::memory_order_relaxed) &&
                rdesc.texture.height == g_gpu.bb_height.load(std::memory_order_relaxed)) {
                resource_view_desc vdesc = dev->get_resource_view_desc(tr->curr_rtvs[0]);
                format fmt = NormalizeColorViewFormat(vdesc.format != format::unknown ? vdesc.format : rdesc.texture.format);
                const bool is_hdr_rt = (fmt == format::r16g16b16a16_float || fmt == format::r10g10b10a2_unorm);
                const bool is_sdr_rt = (tr->curr_rtv_count == 1 && BloomActive() &&
                                        !g_gpu.bb_is_hdr.load(std::memory_order_acquire) && IsSdrColorFormat(fmt));
                if (is_hdr_rt || is_sdr_rt) {
                    tr->curr_res0 = res;
                    tr->curr_rtv_fmt = fmt;
                    tr->rtv_is_fullres_color = true;
                }
            }
        }
    }
    return false;
}

bool OnEndRenderPass(command_list *cmd) {
    if (!cmd || t_in_addon_dispatch || !IsD3D12Device(cmd->get_device()))
        return false;
    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    if (!tr)
        return false;

    const bool has_deferred =
        tr->in_render_pass && IsTrackValid(tr) &&
        (tr->pending_post_tonemap || tr->pending_deferred_preui) &&
        PreUIHookActive() && IsCmdDirectCached(cmd, tr);

    tr->in_render_pass = false;
    tr->curr_rtv_count = 0;
    tr->curr_dsv = { 0 };
    tr->curr_dsv_res = 0;
    tr->curr_res0 = { 0 };
    tr->curr_rtv_fmt = format::unknown;
    tr->rtv_is_fullres_color = false;

    if (!has_deferred)
        return false;

    // ReShade's end_render_pass event fires BEFORE _orig->EndRenderPass(). Close the D3D12 render pass
    // first, flush the deferred Pre-UI compute injection legally outside the render pass, and return
    // true so ReShade does not invoke _orig->EndRenderPass() a second time.
    {
        ScopedAddonDispatch guard;
        cmd->end_render_pass();
    }
    FlushPendingPreUI(cmd, tr, resource_usage::render_target, /*allow_restore_rtvs=*/false);
    return true;
}

void OnBindPipeline(command_list *cmd, pipeline_stage stages, pipeline pipe) {
    if (!cmd || t_in_addon_dispatch || YieldedToUnified()) return;
    if (!IsD3D12Device(cmd->get_device())) return;

    if (stages == pipeline_stage::all_ray_tracing) {
        if (TrackingActive()) {
            if (CmdTrack *tr = GetOrCreateTrack(cmd)) {
                if (IsCmdDirectCached(cmd, tr)) {
                    tr->rt_pipeline = pipe;
                    if (pipe.handle)
                        tr->last_bound_stage = pipeline_stage::all_ray_tracing;
                }
            }
        }
        return;
    }

    if ((stages & pipeline_stage::all_graphics) == 0) {
        if ((stages & pipeline_stage::all_compute) != 0 && TrackingActive()) {
            if (CmdTrack *tr = GetOrCreateTrack(cmd)) {
                if (IsCmdDirectCached(cmd, tr)) {
                    tr->comp_pipeline = pipe;
                    if (pipe.handle)
                        tr->last_bound_stage = pipeline_stage::all_compute;
                }
            }
        }
        return;
    }

    pipeline effective_pipe = pipe;

    // Stage 1: Zero-cost native UE4 BloomCombinePS detection (and optional glare-step / intensity swap).
    // Always record confirmed 3D scene presence even when NativeUE4GlareStep == 0 (Off) so
    // Stage 2 Extra HDR Glow & over-3D video hysteresis stay 100% hash-independent of RenoDX Tonemapper updates.
    bool applied_bloom_blend_scale = false;
    const uint64_t fast = g_native_bloom_fast_handle.load(std::memory_order_acquire);
    if (pipe.handle != 0 && fast != 0 && (fast == 1ull || fast == pipe.handle)) {
        bool matched_bloom_pso = false;
        pipeline rep = { 0 };
        const int native_step = g_native_glare_step_fast.load(std::memory_order_acquire);
        const float bloom_scale = g_native_bloom_scale_fast.load(std::memory_order_acquire);
        const bool want_blend_scale = (std::fabs(bloom_scale - 1.0f) > 1e-4f);
        {
            std::shared_lock<std::shared_mutex> nlock(g_native_bloom_mutex);
            auto it = g_native_bloom_psos.find(pipe.handle);
            if (it != g_native_bloom_psos.end()) {
                matched_bloom_pso = true;
                if (want_blend_scale && it->second.supports_blend_scale && native_step >= 0 && native_step <= 4) {
                    rep = it->second.scaled_variants[native_step];
                    applied_bloom_blend_scale = (rep.handle != 0);
                } else if (native_step >= 1 && native_step <= 4) {
                    rep = it->second.variants[native_step - 1];
                }
            }
        }
        if (matched_bloom_pso) {
            g_saw_3d_bloom_this_frame.store(true, std::memory_order_release);
            g_saw_3d_bloom_since_present.store(true, std::memory_order_release);
            g_preui_bloom_ran_on_render_thread.store(false, std::memory_order_release);
#if WUWA_INCLUDE_EOTF
            const int et = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
            const bool prefg_ring_owns_reset =
                EotfActive() &&
                ((et == 0 && g_det.has_locked_ring.load(std::memory_order_acquire)) ||
                 (et == 2 && g_det.ring_owns_preui_eotf.load(std::memory_order_acquire)));
            if (!prefg_ring_owns_reset)
                g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
            g_saw_3d_output_this_frame.store(true, std::memory_order_release);
            g_last_3d_output_ms.store(GetEotfSteadyNowMs(), std::memory_order_release);
            if (g_saw_video_decode_this_frame.load(std::memory_order_acquire)) {
                g_video_over_3d_active.store(true, std::memory_order_release);
                g_video_pure_frames.store(0, std::memory_order_relaxed);
            }
            if (CmdTrack *bloom_tr = cmd ? cmd->get_private_data<CmdTrack>() : nullptr)
                bloom_tr->saw_3d_output = true;
#else
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
#endif
            if (rep.handle != 0) {
                ScopedAddonDispatch guard;
                cmd->bind_pipeline(stages, rep);
                if (applied_bloom_blend_scale) {
                    if (auto *raw_cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())) {
                        const float bf[4] = { bloom_scale, bloom_scale, bloom_scale, bloom_scale };
                        raw_cl->OMSetBlendFactor(bf);
                        if (CmdTrack *btr = GetOrCreateTrack(cmd))
                            btr->modified_blend_factor = true;
                        g_native_bloom_scale_used_in_session.store(true, std::memory_order_release);
                    }
                }
                effective_pipe = rep;
                g_native_bloom_used_this_frame.store(true, std::memory_order_relaxed);
            }
        }
    }

    // Restore D3D12 default blend factor immediately when UE4 switches away from a scaled BloomCombinePS draw
    // (runs even when Stage 2 TrackingActive() is false so subsequent draws never inherit a custom blend factor).
    if (!applied_bloom_blend_scale && g_native_bloom_scale_used_in_session.load(std::memory_order_acquire)) {
        if (CmdTrack *btr = cmd->get_private_data<CmdTrack>(); btr && btr->modified_blend_factor) {
            if (auto *raw_cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd->get_native())) {
                const float def_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                raw_cl->OMSetBlendFactor(def_bf);
            }
            btr->modified_blend_factor = false;
        }
    }

    if (!TrackingActive()) return;
    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    if (!effective_pipe.handle) {
        tr->gfx_pipeline = { 0 };
        tr->comp_pipeline = { 0 };
        tr->rt_pipeline = { 0 };
        tr->last_bound_stage = static_cast<pipeline_stage>(0);
        return;
    }

    const uint8_t pflags = GetPipelineFlagsCached(tr, effective_pipe);
    if ((pflags & 8u) != 0) {
        tr->comp_pipeline = effective_pipe;
        tr->last_bound_stage = pipeline_stage::all_compute;
        return;
    }

    tr->gfx_pipeline = effective_pipe;
    tr->last_bound_stage = pipeline_stage::all_graphics;

#if WUWA_INCLUDE_EOTF
    if ((pflags & 16u) != 0) {
        const uint64_t now_ms = GetEotfSteadyNowMs();
        const bool prev_latched = g_video_mode_latched.exchange(true, std::memory_order_acq_rel);
        g_saw_video_decode_this_frame.store(true, std::memory_order_release);
        g_last_video_decode_ms.store(now_ms, std::memory_order_release);
        g_video_frames_since_decode.store(0, std::memory_order_relaxed);
        const bool saw_3d_now = tr->saw_3d_output || g_saw_3d_output_this_frame.load(std::memory_order_acquire);
        const uint64_t last_3d_ms = g_last_3d_output_ms.load(std::memory_order_acquire);
        const bool recent_3d = (last_3d_ms != 0 && now_ms >= last_3d_ms && (now_ms - last_3d_ms) <= kVideoRecent3dWindowMs);
        if (saw_3d_now) {
            g_video_over_3d_active.store(true, std::memory_order_release);
            g_video_pure_frames.store(0, std::memory_order_relaxed);
        }
        const bool diag_active_now = IsEotfDiagLogActive();
        const uint64_t until_ms = diag_active_now ? g_diag_log_until_ms.load(std::memory_order_relaxed) : 0ull;
        const bool first_in_diag_window = diag_active_now &&
            (until_ms != 0 && g_diag_video_logged_until_ms.exchange(until_ms, std::memory_order_acq_rel) != until_ms);
        if (!prev_latched || first_in_diag_window) {
            uint32_t rtv_w = 0, rtv_h = 0, vid_ps_hash = 0;
            const uint64_t rtv0_handle = tr->curr_res0.handle
                ? tr->curr_res0.handle
                : ((tr->curr_rtv_count > 0) ? tr->curr_rtv_res[0] : 0ull);
            if (rtv0_handle) {
                if (device *dev = cmd->get_device()) {
                    const resource_desc rd = dev->get_resource_desc(resource{ rtv0_handle });
                    rtv_w = rd.texture.width;
                    rtv_h = rd.texture.height;
                }
            }
            {
                std::shared_lock<std::shared_mutex> plock(g_pipe_mutex);
                auto vit = g_video_hash_pipelines.find(effective_pipe.handle);
                if (vit != g_video_hash_pipelines.end())
                    vid_ps_hash = vit->second;
            }
            if (!prev_latched) {
                RecordEotfFlightEvent(
                    "Video latch ON (hash=0x%08X saw3d=%d recent3d=%d rtv=%ux%u fullres=%d)",
                    vid_ps_hash, saw_3d_now ? 1 : 0, recent_3d ? 1 : 0,
                    rtv_w, rtv_h, tr->rtv_is_fullres_color ? 1 : 0);
            }
            if (diag_active_now) {
                char msg[224] = {};
                std::snprintf(msg, sizeof(msg),
                    "WuWa_GlareBloom_EOTF [diag]: Video latch %s (hash=0x%08X saw3d=%d recent3d=%d rtv=%ux%u fullres=%d)",
                    prev_latched ? "ACTIVE" : "ON", vid_ps_hash, saw_3d_now ? 1 : 0, recent_3d ? 1 : 0,
                    rtv_w, rtv_h, tr->rtv_is_fullres_color ? 1 : 0);
                reshade::log::message(reshade::log::level::info, msg);
            }
        }
    } else if ((pflags & 4u) != 0) {
        // Record 3D Output/Tonemapper PSO presence and steady timestamp for over-3D isolation.
        tr->saw_3d_output = true;
        g_saw_3d_output_this_frame.store(true, std::memory_order_release);
        g_last_3d_output_ms.store(GetEotfSteadyNowMs(), std::memory_order_release);
        if (g_saw_video_decode_this_frame.load(std::memory_order_acquire)) {
            g_video_over_3d_active.store(true, std::memory_order_release);
            g_video_pure_frames.store(0, std::memory_order_relaxed);
        }
    }
#endif

    if (!PreUIHookActive() || !IsTrackValid(tr))
        return;

    if (!tr->in_render_pass && (tr->pending_post_tonemap || tr->pending_deferred_preui)) {
        FlushPendingPreUI(cmd, tr, resource_usage::render_target);
        return;
    }

    if ((pflags & 2u) != 0) {
        g_saw_ui_this_frame.store(true, std::memory_order_relaxed);
        if (tr->rtv_is_fullres_color)
            TryTriggerExactUIHash(cmd, tr);
    }
}

void RecordPushedConstants(std::array<PushedConstEntry, kMaxTrackedConstEntries> &arr,
                           uint32_t &arr_count,
                           uint32_t layout_param, uint32_t first, uint32_t count, const void *values) {
    if (!values || count == 0 || first >= kMaxTrackedConstDwords) return;
    const uint32_t end = (std::min)(first + count, kMaxTrackedConstDwords);
    const uint32_t copy_count = end - first;
    const uint64_t span_mask = (copy_count >= 64u)
        ? ~0ull
        : (((1ull << copy_count) - 1ull) << first);

    PushedConstEntry *slot = nullptr;
    for (uint32_t i = 0; i < arr_count; ++i) {
        if (arr[i].param == layout_param) {
            slot = &arr[i];
            break;
        }
    }
    if (!slot) {
        if (arr_count >= kMaxTrackedConstEntries) return;
        slot = &arr[arr_count++];
        slot->param      = layout_param;
        slot->dirty_mask = span_mask;
    } else {
        slot->dirty_mask |= span_mask;
    }
    std::memcpy(slot->values.data() + first, values, copy_count * sizeof(uint32_t));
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

void RecordRootDesc(std::array<RootDescEntry, kMaxTrackedRootDescs> &arr,
                    uint32_t &arr_count,
                    uint32_t layout_param, const descriptor_table_update &update) {
    RootDescEntry entry{};
    entry.param = layout_param;
    if (update.type == descriptor_type::constant_buffer ||
        update.type == descriptor_type::shader_storage_buffer) {
        entry.type = descriptor_type::constant_buffer;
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

    for (uint32_t i = 0; i < arr_count; ++i) {
        if (arr[i].param == layout_param) {
            arr[i] = entry;
            return;
        }
    }
    if (arr_count < kMaxTrackedRootDescs)
        arr[arr_count++] = entry;
}

void OnBindDescriptorTables(command_list *cmd, shader_stage stages, pipeline_layout layout,
                            uint32_t first, uint32_t count, const descriptor_table *tables,
                            uint32_t, const uint32_t *) {
    if (!cmd || !TrackingActive()) return;
    device *dev = cmd->get_device();
    if (!IsD3D12Device(dev)) return;

    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    if (!layout.handle) {
        if (count > 0 && tables) {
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
            tr->gfx_root_layout = { 0 };
            tr->gfx_table_mask = 0;
            tr->gfx_const_count = 0;
            tr->gfx_root_desc_count = 0;
            tr->comp_root_layout = { 0 };
            tr->comp_table_mask = 0;
            tr->comp_const_count = 0;
            tr->comp_root_desc_count = 0;
        }
        return;
    }

    if (count > 0 && tables) {
        for (uint32_t i = 0; i < count; ++i)
            TrackDescriptorTableHeap(dev, tr, tables[i]);
    }

    if ((stages & shader_stage::all_graphics) != 0) {
        if (count == 0 || tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout = layout;
            tr->gfx_table_mask = 0;
            tr->gfx_const_count = 0;
            tr->gfx_root_desc_count = 0;
        }
        if (count > 0 && tables) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t slot = first + i;
                if (slot < kMaxTrackedTableSlots) {
                    tr->gfx_tables[slot] = tables[i];
                    tr->gfx_table_mask |= (1ull << slot);
                }
            }
        }
    }

    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != 0) {
        if (count == 0 || tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout = layout;
            tr->comp_table_mask = 0;
            tr->comp_const_count = 0;
            tr->comp_root_desc_count = 0;
        }
        if (count > 0 && tables) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t slot = first + i;
                if (slot < kMaxTrackedTableSlots) {
                    tr->comp_tables[slot] = tables[i];
                    tr->comp_table_mask |= (1ull << slot);
                }
            }
        }
    }
}

void OnPushConstants(command_list *cmd, shader_stage stages, pipeline_layout layout,
                     uint32_t layout_param, uint32_t first, uint32_t count, const void *values) {
    if (!cmd || !TrackingActive() || !layout.handle || !values || count == 0) return;
    if (!IsD3D12Device(cmd->get_device())) return;

    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    if ((stages & shader_stage::all_graphics) != 0) {
        if (tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout = layout;
            tr->gfx_table_mask = 0;
            tr->gfx_const_count = 0;
            tr->gfx_root_desc_count = 0;
        }
        RecordPushedConstants(tr->gfx_consts, tr->gfx_const_count, layout_param, first, count, values);
    }

    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != 0) {
        if (tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout = layout;
            tr->comp_table_mask = 0;
            tr->comp_const_count = 0;
            tr->comp_root_desc_count = 0;
        }
        RecordPushedConstants(tr->comp_consts, tr->comp_const_count, layout_param, first, count, values);
    }
}

void OnPushDescriptors(command_list *cmd, shader_stage stages, pipeline_layout layout,
                       uint32_t layout_param, const descriptor_table_update &update) {
    if (!cmd || !TrackingActive() || !layout.handle) return;
    if (!IsD3D12Device(cmd->get_device())) return;

    CmdTrack *tr = GetOrCreateTrack(cmd);
    if (!tr || !IsCmdDirectCached(cmd, tr)) return;

    const bool is_inline = IsInlineRootDescriptorUpdate(update);

    if ((stages & shader_stage::all_graphics) != 0) {
        if (tr->gfx_root_layout.handle != layout.handle) {
            tr->gfx_root_layout = layout;
            tr->gfx_table_mask = 0;
            tr->gfx_const_count = 0;
            tr->gfx_root_desc_count = 0;
        }
        if (is_inline)
            RecordRootDesc(tr->gfx_root_descs, tr->gfx_root_desc_count, layout_param, update);
    }

    if ((stages & (shader_stage::all_compute | shader_stage::all_ray_tracing)) != 0) {
        if (tr->comp_root_layout.handle != layout.handle) {
            tr->comp_root_layout = layout;
            tr->comp_table_mask = 0;
            tr->comp_const_count = 0;
            tr->comp_root_desc_count = 0;
        }
        if (is_inline)
            RecordRootDesc(tr->comp_root_descs, tr->comp_root_desc_count, layout_param, update);
    }
}

void CheckPreUITrigger(command_list *cmd, uint32_t vert_or_idx_count, uint32_t instance_count) {
    if (!cmd || !PreUIHookActive()) return;
    device *dev = cmd->get_device();
    if (!IsD3D12Device(dev)) return;

    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    if (!IsTrackValid(tr))
        return;

    if (!tr->in_render_pass && (tr->pending_post_tonemap || tr->pending_deferred_preui)) {
        FlushPendingPreUI(cmd, tr, resource_usage::render_target);
        return;
    }
    if (tr->in_render_pass && tr->pending_post_tonemap)
        return;

    if (!tr->rtv_is_fullres_color) return;

    const uint8_t pflags = GetPipelineFlagsCached(tr, tr->gfx_pipeline);

    if ((pflags & 4u) != 0) {
        tr->pending_post_tonemap = true;
        tr->pending_tonemap_res = tr->curr_res0;
        tr->pending_tonemap_fmt = tr->curr_rtv_fmt;
        return;
    }

    if ((pflags & 2u) != 0) {
        g_saw_ui_this_frame.store(true, std::memory_order_relaxed);
        TryTriggerExactUIHash(cmd, tr);
        return;
    }

    const bool is_blended = (pflags & 1u) != 0;
    if (!is_blended) {
        // Always record the full-res post-process scene target even when Strict3DOnly is ON so
        // TryTriggerExactUIHash / Blend Fallback can hook Pre-UI cleanly when BloomCombinePS confirms 3D.
        if (tr->curr_dsv.handle == 0 && vert_or_idx_count <= 6 && instance_count == 1) {
            g_frame_scene_res.store(tr->curr_res0.handle, std::memory_order_release);
            g_frame_scene_fmt.store(static_cast<uint32_t>(tr->curr_rtv_fmt), std::memory_order_release);
        }
        return;
    }

    const bool eotf_preui =
#if WUWA_INCLUDE_EOTF
        EotfPreUIActive();
#else
        false;
#endif
    const bool saw_3d_bloom = g_saw_3d_bloom_this_frame.load(std::memory_order_acquire);
    if (g_strict_3d_only_fast.load(std::memory_order_acquire) && !eotf_preui && !saw_3d_bloom)
        return;

    const uint64_t scene_handle = g_frame_scene_res.load(std::memory_order_acquire);
    if (scene_handle != 0 && tr->curr_res0.handle == scene_handle && IsD3D12DirectCommandList(cmd)) {
        const format scene_fmt = static_cast<format>(g_frame_scene_fmt.load(std::memory_order_acquire));
        if (tr->in_render_pass) {
            tr->pending_deferred_preui        = true;
            tr->pending_deferred_confirmed_3d = saw_3d_bloom;
            tr->pending_deferred_res          = resource{ scene_handle };
            tr->pending_deferred_fmt          = scene_fmt;
            tr->pending_deferred_hook_id      = 3;
            return;
        }
        if (g_ran_pre_ui_this_frame.exchange(true, std::memory_order_acq_rel))
            return;

        const D3D12HeapSnapshot heap_snap = SnapshotD3D12DescriptorHeaps(
            cmd, tr->gfx_root_layout.handle, tr->comp_root_layout.handle);
        ScopedAddonDispatch guard;
        if (ExecutePreUIPasses(cmd, dev, resource{ scene_handle }, scene_fmt, resource_usage::render_target, /*is_confirmed_3d=*/saw_3d_bloom)) {
            RestoreGraphicsState(cmd, *tr, true, &heap_snap);
            SetBloomHookPath(3);
        } else {
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
        }
    }
}

bool OnDraw(command_list *cmd, uint32_t vertex_count, uint32_t instance_count, uint32_t, uint32_t) {
    CheckPreUITrigger(cmd, vertex_count, instance_count);
    return false;
}

bool OnDrawIndexed(command_list *cmd, uint32_t index_count, uint32_t instance_count, uint32_t, int32_t, uint32_t) {
    CheckPreUITrigger(cmd, index_count, instance_count);
    return false;
}

#if WUWA_INCLUDE_EOTF
bool OnCopyResource(command_list *cmd, resource source, resource dest) {
    if (t_in_addon_dispatch || !cmd || !TrackingActive() || !dest.handle) return false;
    if (IsD3D12Device(cmd->get_device()))
        RecordFullResCopyWrite(cmd, cmd->get_private_data<CmdTrack>(), source.handle, dest.handle);
    return false;
}

bool OnCopyTextureRegion(command_list *cmd, resource source, uint32_t src_subresource, const subresource_box *src_box,
                         resource dest, uint32_t dst_subresource, const subresource_box *dst_box, filter_mode) {
    if (t_in_addon_dispatch || !cmd || !TrackingActive() || !dest.handle) return false;
    if (IsD3D12Device(cmd->get_device()))
        RecordFullResCopyWrite(cmd, cmd->get_private_data<CmdTrack>(), source.handle, dest.handle,
                               src_box, dst_box, src_subresource, dst_subresource);
    return false;
}
#endif // WUWA_INCLUDE_EOTF

void OnExecuteCommandList(command_queue *queue, command_list *cmd) {
    if (!queue || !cmd) return;
    device *qdev = queue->get_device();
    if (!IsPrimaryDevice(qdev)) return;

    const bool is_gfx_queue = (static_cast<uint32_t>(queue->get_type() & command_queue_type::graphics) != 0);
    if (is_gfx_queue)
        g_queue.store(queue, std::memory_order_release);

    CmdTrack *tr = cmd->get_private_data<CmdTrack>();
    const uint64_t qkey = GetQueueNativeKey(queue);
    const bool need_reg_queue = (is_gfx_queue || tr != nullptr) &&
                                !g_gpu.IsKnownExecQueueKey(qkey);

    if (!tr) {
        if (need_reg_queue) {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            GetOrCreateQueueFenceLocked(qdev, queue);
        }
        return;
    }

#if WUWA_INCLUDE_EOTF
    const uint64_t cl_closed_seq = tr->closed_exec_seq;
    tr->closed_exec_seq = 0;

    g_det.ProcessExecuteCommandList(
        tr->written_fullres_in_cmd.data(), tr->written_fullres_count,
        tr->rtv_written_fullres_in_cmd.data(), tr->rtv_written_fullres_count,
        tr->transitioned_fullres.data(), tr->transitioned_fullres_count,
        tr->wrote_swapchain_bb);
    tr->written_fullres_count = 0;
    tr->rtv_written_fullres_count = 0;
    tr->transitioned_fullres_count = 0;
    tr->wrote_swapchain_bb = false;

    if (tr->preui_wrote_clean_bb) {
        tr->preui_wrote_clean_bb = false;
        g_preui_clean_exec_ready.store(true, std::memory_order_release);
    }
    tr->preui_bound_bb = 0;

    const bool touched_eotf = tr->touched_eotf_gpu_state;
    tr->touched_eotf_gpu_state = false;
    const int src_slot = tr->pending_src_slot;
    const int ts_slot  = tr->pending_ts_slot;
    tr->pending_src_slot = -1;
    tr->pending_ts_slot  = -1;
    if (src_slot < 0 && ts_slot < 0 && !touched_eotf) {
        if (need_reg_queue || (is_gfx_queue && g_gpu.any_post_submit_pending.load(std::memory_order_acquire))) {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            QueueFenceState *qf = GetOrCreateQueueFenceLocked(qdev, queue);
            if (qf && g_gpu.any_post_submit_pending.load(std::memory_order_acquire) &&
                cl_closed_seq >= g_gpu.pending_post_signal_arm_seq) {
                StampPendingPostSubmitFencesLocked(qdev, qf->token);
            }
        }
        return;
    }

    std::lock_guard<std::mutex> glock(g_gpu_mutex);
    // Stamp any prior batch's pre-submit CL on this same queue ONLY when this CL was closed
    // after the previous ExecuteCommandLists batch entered (never inside the same multi-CL batch).
    if (QueueFenceState *cur_qf = GetOrCreateQueueFenceLocked(qdev, queue)) {
        if (g_gpu.any_post_submit_pending.load(std::memory_order_acquire) &&
            cl_closed_seq >= g_gpu.pending_post_signal_arm_seq) {
            StampPendingPostSubmitFencesLocked(qdev, cur_qf->token);
        }
        g_gpu.last_worker_queue_token = cur_qf->token;
        g_gpu.last_eotf_worker_qkey.store(qkey, std::memory_order_release);
    }
    uint64_t f_tok = 0;
    uint64_t f_val = 0;
    if (SignalQueueFenceLocked(qdev, queue, f_tok, f_val, /*allow_api_flush=*/false)) {
        g_gpu.last_worker_queue_token = f_tok;
        g_gpu.last_eotf_worker_qkey.store(qkey, std::memory_order_release);
        bool armed_post_signal = false;
        if (touched_eotf) {
            g_gpu.last_writer_queue_token = f_tok;
            g_gpu.last_writer_fence_val   = f_val;
            g_gpu.last_writer_needs_post_signal = true;
            armed_post_signal = true;
        }
        if (src_slot >= 0 && src_slot < 2) {
            g_gpu.eotf_io.slot_fence_token[src_slot]       = f_tok;
            g_gpu.eotf_io.slot_fence_val[src_slot]         = f_val;
            g_gpu.eotf_io.slot_needs_post_signal[src_slot] = true;
            g_gpu.eotf_io.slot_valid[src_slot]             = true;
            g_gpu.eotf_io.last_captured_slot               = src_slot;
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
#else
    if (need_reg_queue) {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        GetOrCreateQueueFenceLocked(qdev, queue);
    }
#endif
}

// ============================================================================
// Runtime, Swapchain & Present Lifecycle
// ============================================================================

void UpdateBackbufferInfoFromSwapchain(swapchain *sc) {
    if (!sc) return;
    device *dev = sc->get_device();
    if (!IsD3D12Device(dev) || sc->get_back_buffer_count() == 0) return;

    const color_space sc_cs = sc->get_color_space();
    g_gpu.bb_color_space.store(static_cast<int>(sc_cs), std::memory_order_release);

    const uint32_t prev_w = g_gpu.bb_width.load(std::memory_order_relaxed);
    const uint32_t prev_h = g_gpu.bb_height.load(std::memory_order_relaxed);
    const uint32_t prev_f = g_gpu.bb_format.load(std::memory_order_relaxed);
    bool meta_changed = (prev_w == 0 || prev_h == 0 || prev_f == 0);

    const resource bb = sc->get_current_back_buffer();
    const resource target_bb = bb.handle ? bb : sc->get_back_buffer(0);
    if (target_bb.handle) {
        const resource_desc bb_desc = dev->get_resource_desc(target_bb);
        if (bb_desc.texture.width >= 64 && bb_desc.texture.height >= 64) {
            if (bb_desc.texture.width != prev_w ||
                bb_desc.texture.height != prev_h ||
                static_cast<uint32_t>(bb_desc.texture.format) != prev_f) {
                g_gpu.bb_width.store(bb_desc.texture.width, std::memory_order_release);
                g_gpu.bb_height.store(bb_desc.texture.height, std::memory_order_release);
                g_gpu.bb_format.store(static_cast<uint32_t>(bb_desc.texture.format), std::memory_order_release);
                meta_changed = true;
            }
        }
    }

    const uint32_t bb_count = sc->get_back_buffer_count();
    uint64_t bbs[16] = {};
    uint32_t valid_bbs = 0;
    for (uint32_t i = 0; i < bb_count && valid_bbs < 16u; ++i) {
        const resource r = sc->get_back_buffer(i);
        if (r.handle) bbs[valid_bbs++] = r.handle;
    }
    const uint32_t prev_bb_cnt = g_gpu.bb_handle_count.load(std::memory_order_relaxed);
    bool fast_bbs_changed = (prev_bb_cnt != valid_bbs);
    if (!fast_bbs_changed) {
        for (uint32_t i = 0; i < valid_bbs; ++i) {
            if (g_gpu.bb_handles[i].load(std::memory_order_relaxed) != bbs[i]) {
                fast_bbs_changed = true;
                break;
            }
        }
    }
    if (fast_bbs_changed) {
        for (uint32_t i = 0; i < valid_bbs; ++i)
            g_gpu.bb_handles[i].store(bbs[i], std::memory_order_relaxed);
        for (uint32_t i = valid_bbs; i < 16u; ++i)
            g_gpu.bb_handles[i].store(0, std::memory_order_relaxed);
        g_gpu.bb_handle_count.store(valid_bbs, std::memory_order_release);
        meta_changed = true;
    }

#if WUWA_INCLUDE_EOTF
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
    if (bbs_changed) {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_swapchain_backbuffers.clear();
        for (uint32_t i = 0; i < valid_bbs; ++i)
            g_swapchain_backbuffers.insert(bbs[i]);
        meta_changed = true;
    }
#endif

    bool need_output_probe = meta_changed;
    if (!need_output_probe && sc_cs == color_space::unknown) {
        const int64_t now_ms = fo32_runtime::HotkeyEdgeTracker::SteadyNowMs();
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        if (g_gpu.last_dxgi_output_probe_ms == 0 || (now_ms - g_gpu.last_dxgi_output_probe_ms) >= 2000)
            need_output_probe = true;
    }

    if (meta_changed || need_output_probe) {
        bool supports_srv = false;
        bool supports_uav = false;
        color_space out_fallback = color_space::unknown;
        if (const uint64_t nat = sc->get_native()) {
            auto *dxgi_sc = reinterpret_cast<IDXGISwapChain *>(nat);
            if (meta_changed) {
                DXGI_SWAP_CHAIN_DESC scd = {};
                if (SUCCEEDED(dxgi_sc->GetDesc(&scd))) {
                    supports_srv = ((scd.BufferUsage & DXGI_USAGE_SHADER_INPUT) != 0);
                    supports_uav = ((scd.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) != 0);
                }
            }
            if (need_output_probe) {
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
        if (need_output_probe) {
            g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(out_fallback), std::memory_order_release);
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            g_gpu.last_dxgi_output_probe_ms = fo32_runtime::HotkeyEdgeTracker::SteadyNowMs();
        }
    }

    const color_space eff_cs = ResolveSwapchainColorSpace();
    const format cur_bb_fmt = static_cast<format>(g_gpu.bb_format.load(std::memory_order_acquire));
    const bool new_bb_is_hdr = ComputeSwapchainIsHdr(eff_cs, cur_bb_fmt);
    const bool prev_bb_is_hdr = g_gpu.bb_is_hdr.exchange(new_bb_is_hdr, std::memory_order_acq_rel);
    if (prev_bb_is_hdr != new_bb_is_hdr)
        g_tracking_epoch.fetch_add(1, std::memory_order_acq_rel);
}

void OnInitDevice(device *dev) {
    RefreshModuleCrossLocks();
    if (!IsD3D12Device(dev)) return;
    device *expected = nullptr;
    if (g_primary_device.compare_exchange_strong(expected, dev, std::memory_order_acq_rel)) {
#if WUWA_INCLUDE_EOTF
        g_enhanced_barriers_detected.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        g_gpu.status_note.clear();
#endif
    }
}

void OnInitSwapchain(swapchain *sc, bool) {
    RefreshModuleCrossLocks();
    if (!sc) return;
    device *dev = sc->get_device();
    if (!IsD3D12Device(dev)) return;

    uint32_t sc_w = 0, sc_h = 0;
    if (sc->get_back_buffer_count() > 0) {
        const resource bb0 = sc->get_back_buffer(0);
        if (bb0.handle) {
            const resource_desc bd = dev->get_resource_desc(bb0);
            sc_w = bd.texture.width;
            sc_h = bd.texture.height;
        }
    }

    swapchain *primary_sc = g_primary_swapchain.load(std::memory_order_acquire);
    void *sc_hwnd = sc->get_hwnd();
    void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);

    const bool replacing_primary_sc = (primary_sc != nullptr && sc != primary_sc);
    if (sc != primary_sc) {
        // W2-6: Ignore tiny splash/launcher/hidden swapchains (< 640x360).
        if (sc_w < 640u || sc_h < 360u)
            return;
        if (primary_sc != nullptr) {
            // Allow same-HWND swapchain A -> B replacement (e.g. Streamline/FSR proxy swap);
            // ignore unrelated secondary-window swapchains.
            if (sc_hwnd == nullptr || main_hwnd == nullptr || sc_hwnd != main_hwnd)
                return;
        } else if (main_hwnd != nullptr && sc_hwnd != nullptr && sc_hwnd != main_hwnd) {
            return;
        }
        g_primary_swapchain.store(sc, std::memory_order_release);
    }

    if (replacing_primary_sc) {
        {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            DestroyTargetSrvCacheLocked(dev, true);
        }
#if WUWA_INCLUDE_EOTF
        g_ran_pre_ui_eotf_this_frame.store(false, std::memory_order_release);
        g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
        g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
        g_need_postui_hud_measure.store(false, std::memory_order_release);
        if (!g_hud_apl_cleared.load(std::memory_order_acquire))
            g_hud_apl_clear_pending.store(true, std::memory_order_release);
        g_gpu.running_prefg.store(false, std::memory_order_release);
        g_gpu.running_preui_eotf.store(false, std::memory_order_release);
        ResetPreUiShotTracking();
        {
            std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
            g_swapchain_backbuffers.clear();
        }
        {
            std::lock_guard<std::mutex> dlock(g_det.mutex);
            g_det.ResetAllLocked();
        }
#endif
    }

    if (sc_hwnd != nullptr)
        g_main_hwnd.store(sc_hwnd, std::memory_order_release);
    g_primary_device.store(dev, std::memory_order_release);
    UpdateBackbufferInfoFromSwapchain(sc);
}

void OnDestroySwapchain(swapchain *sc, bool resize) {
    if (!sc) return;
    device *dev = sc->get_device();
    if (!IsD3D12Device(dev)) return;

    // W2-6: Gate strictly on exact g_primary_swapchain pointer identity so destroying
    // an older same-HWND swapchain A never wipes live swapchain B.
    if (g_primary_swapchain.load(std::memory_order_acquire) != sc)
        return;

    g_gpu.bb_width.store(0, std::memory_order_relaxed);
    g_gpu.bb_height.store(0, std::memory_order_relaxed);
    g_gpu.bb_format.store(0, std::memory_order_relaxed);
    g_gpu.bb_color_space.store(static_cast<int>(color_space::unknown), std::memory_order_release);
    g_gpu.dxgi_output_cs_fallback.store(static_cast<int>(color_space::unknown), std::memory_order_release);
    g_gpu.bb_is_hdr.store(true, std::memory_order_release);
    g_gpu.bb_handle_count.store(0, std::memory_order_release);
    for (auto &h : g_gpu.bb_handles) h.store(0, std::memory_order_relaxed);
    g_frame_scene_res.store(0, std::memory_order_release);
    g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
    g_ran_prefg_bloom_this_frame.store(false, std::memory_order_release);
    g_saw_3d_bloom_this_frame.store(false, std::memory_order_release);
    g_saw_3d_bloom_since_present.store(false, std::memory_order_release);
    g_presents_without_3d_bloom.store(0, std::memory_order_relaxed);
    g_preui_bloom_ran_on_render_thread.store(false, std::memory_order_release);
    g_bloom_ran_since_present.store(false, std::memory_order_release);
    g_saw_ui_this_frame.store(false, std::memory_order_release);
#if WUWA_INCLUDE_EOTF
    g_last_bloom_ring_slot_gen.store(0, std::memory_order_release);
    g_flight_last_hook_path.store(-1, std::memory_order_release);
    g_ran_pre_ui_eotf_this_frame.store(false, std::memory_order_release);
    g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
    g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
    g_need_postui_hud_measure.store(false, std::memory_order_release);
    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
        g_hud_apl_clear_pending.store(true, std::memory_order_release);
    g_video_mode_latched.store(false, std::memory_order_release);
    g_saw_video_decode_this_frame.store(false, std::memory_order_release);
    g_saw_3d_output_this_frame.store(false, std::memory_order_release);
    g_video_over_3d_active.store(false, std::memory_order_release);
    g_video_pure_frames.store(0, std::memory_order_relaxed);
    g_last_video_decode_ms.store(0, std::memory_order_release);
    g_last_3d_output_ms.store(0, std::memory_order_release);
    g_diag_video_logged_until_ms.store(0, std::memory_order_release);
    g_flight_last_bh_mode.store(-1, std::memory_order_release);
    g_video_frames_since_decode.store(0, std::memory_order_relaxed);
    RecordEotfFlightEvent("Swapchain/Device reset");
    ResetPreUiShotTracking();
    g_gpu.running_prefg.store(false, std::memory_order_release);
    g_gpu.running_preui_eotf.store(false, std::memory_order_release);
#endif

    {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        const bool has_glare_res = (g_gpu.mip_width != 0 || g_gpu.io_cache[0].width != 0 || g_gpu.io_cache[1].width != 0);
#if WUWA_INCLUDE_EOTF
        const bool has_eotf_res = (g_gpu.eotf_res_w != 0 || g_gpu.eotf_io.width != 0 ||
                                   g_gpu.eotf_io.shot_backup.valid() ||
                                   g_gpu.eotf_io.inv_src.valid() || g_gpu.eotf_io.inv_out.valid() ||
                                   g_gpu.hud_measure_copy.valid());
#else
        constexpr bool has_eotf_res = false;
#endif
        if (has_glare_res || has_eotf_res) {
            DestroyGlareResolutionTexturesLocked(dev, true);
#if WUWA_INCLUDE_EOTF
            DestroyEotfResolutionTexturesLocked(dev, true);
#endif
        }
    }

#if WUWA_INCLUDE_EOTF
    {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_swapchain_backbuffers.clear();
    }
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.ResetAllLocked();
    }
#endif

    if (!resize) {
        swapchain *expected_sc = sc;
        if (g_primary_swapchain.compare_exchange_strong(expected_sc, nullptr, std::memory_order_acq_rel))
            g_main_hwnd.store(nullptr, std::memory_order_release);
    }
}

void OnInitEffectRuntime(effect_runtime *runtime) {
    RefreshModuleCrossLocks();
    if (!runtime) return;
    device *dev = runtime->get_device();
    if (!IsD3D12Device(dev)) return;

    void *rt_hwnd = runtime->get_hwnd();
    void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);
    if (main_hwnd != nullptr && rt_hwnd != nullptr && rt_hwnd != main_hwnd)
        return;

    if (runtime->get_back_buffer_count() > 0) {
        const resource bb0 = runtime->get_back_buffer(0);
        if (bb0.handle) {
            const resource_desc bd = dev->get_resource_desc(bb0);
            if (bd.texture.width < 640u || bd.texture.height < 360u)
                return;
        }
    }

    g_runtime.store(runtime, std::memory_order_release);
    g_primary_device.store(dev, std::memory_order_release);
    if (command_queue *q = runtime->get_command_queue())
        g_queue.store(q, std::memory_order_release);
    if (rt_hwnd != nullptr)
        g_main_hwnd.store(rt_hwnd, std::memory_order_release);

#if WUWA_INCLUDE_EOTF
    g_shot_ctrl.InvalidateHotkeyCache();
    g_shot_ctrl.EnsureOverlayRegisteredIfDraining(OnSuppressScreenshotOverlay);
#endif
    LoadSettings(runtime);
    if (g_sync_renodx_fast.load(std::memory_order_acquire))
        UpdateRenoDXSync(true);
}

void OnDestroyEffectRuntime(effect_runtime *runtime) {
    effect_runtime *expected = runtime;
    if (g_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
        g_overlay_open.store(false, std::memory_order_release);
        SetOverlayTextTrackerRegistered(false);
#if WUWA_INCLUDE_EOTF
        g_shot_ctrl.OnRuntimeReset(OnSuppressScreenshotOverlay);
#endif
        fo32_runtime::FlushAsyncIniSaverSync();
    }
}

void OnDestroyCommandQueue(command_queue *queue) {
    if (!queue) return;
    command_queue *expected = queue;
    g_queue.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    const uint64_t key = GetQueueNativeKey(queue);
    std::lock_guard<std::mutex> glock(g_gpu_mutex);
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

#if WUWA_INCLUDE_EOTF
    if (g_gpu.last_writer_queue_token == qf.token) {
        g_gpu.last_writer_queue_token = 0;
        g_gpu.last_writer_fence_val = 0;
        g_gpu.last_writer_needs_post_signal = false;
    }
    if (g_gpu.last_present_queue_token == qf.token)
        g_gpu.last_present_queue_token = 0;
    if (g_gpu.last_worker_queue_token == qf.token) {
        g_gpu.last_worker_queue_token = 0;
        g_gpu.last_eotf_worker_qkey.store(0, std::memory_order_release);
    }
    for (int s = 0; s < 2; ++s) {
        if (g_gpu.eotf_io.slot_fence_token[s] == qf.token) {
            g_gpu.eotf_io.slot_fence_token[s] = 0;
            g_gpu.eotf_io.slot_fence_val[s] = 0;
            g_gpu.eotf_io.slot_needs_post_signal[s] = false;
            if (!drained)
                g_gpu.eotf_io.slot_valid[s] = false;
        }
        if (g_gpu.eotf_io.slot_reader_token[s] == qf.token) {
            g_gpu.eotf_io.slot_reader_token[s] = 0;
            g_gpu.eotf_io.slot_reader_val[s] = 0;
        }
    }
    UpdateAnyPostSubmitPendingLocked();
    for (uint32_t s = 0; s < GpuState::kTsSlots; ++s) {
        if (g_gpu.ts_fence_token[s] == qf.token) {
            g_gpu.ts_in_flight[s] = false;
            g_gpu.ts_fence_token[s] = 0;
            g_gpu.ts_fence_val[s] = 0;
            g_gpu.ts_needs_post_signal[s] = false;
        }
    }
    UpdateAnyPostSubmitPendingLocked();
#else
    (void)drained;
#endif
}

void OnDestroyDevice(device *dev) {
    if (!IsD3D12Device(dev)) return;
    device *primary_dev = g_primary_device.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        const bool is_primary = (dev == primary_dev) || (g_gpu.dev != nullptr && dev == g_gpu.dev);
        if (!is_primary) {
            DestroyQueueFencesLocked(dev);
            return;
        }
        if (command_queue *q = g_queue.load(std::memory_order_acquire)) {
            if (q->get_device() == dev) {
                q->wait_idle();
                g_queue.compare_exchange_strong(q, nullptr, std::memory_order_acq_rel);
            }
        }
        // Drain GPU work across all tracked queues BEFORE destroying active, persistent, or retired resources.
        DrainAllQueueFencesLocked(dev, true);
        FlushAllRetiredGpuObjectsLocked(dev);
        DestroyGlareGpuLocked(dev);
#if WUWA_INCLUDE_EOTF
        DestroyEotfGpuLocked(dev);
#endif
        DestroyQueueFencesLocked(dev);
        g_gpu.dev = nullptr;
    }

    device *expected_dev = dev;
    if (g_primary_device.compare_exchange_strong(expected_dev, nullptr, std::memory_order_acq_rel)) {
        g_primary_swapchain.store(nullptr, std::memory_order_release);
        g_queue.store(nullptr, std::memory_order_release);
        g_main_hwnd.store(nullptr, std::memory_order_release);
        fo32_runtime::ShutdownAsyncIniSaver();
    }

    g_pre_ui_seen_in_session.store(false, std::memory_order_relaxed);
    g_saw_ui_this_frame.store(false, std::memory_order_relaxed);
    g_ran_pre_ui_this_frame.store(false, std::memory_order_relaxed);
    g_ran_prefg_bloom_this_frame.store(false, std::memory_order_relaxed);
    g_saw_3d_bloom_this_frame.store(false, std::memory_order_release);
    g_saw_3d_bloom_since_present.store(false, std::memory_order_release);
    g_presents_without_3d_bloom.store(0, std::memory_order_relaxed);
    g_preui_bloom_ran_on_render_thread.store(false, std::memory_order_release);
    g_bloom_ran_since_present.store(false, std::memory_order_release);
    g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
#if WUWA_INCLUDE_EOTF
    g_last_bloom_ring_slot_gen.store(0, std::memory_order_release);
    g_flight_last_hook_path.store(-1, std::memory_order_release);
    g_enhanced_barriers_detected.store(false, std::memory_order_release);
    g_ran_pre_ui_eotf_this_frame.store(false, std::memory_order_release);
    g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
    g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
    g_need_postui_hud_measure.store(false, std::memory_order_release);
    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
        g_hud_apl_clear_pending.store(true, std::memory_order_release);
    g_video_mode_latched.store(false, std::memory_order_release);
    g_saw_video_decode_this_frame.store(false, std::memory_order_release);
    g_saw_3d_output_this_frame.store(false, std::memory_order_release);
    g_video_over_3d_active.store(false, std::memory_order_release);
    g_video_pure_frames.store(0, std::memory_order_relaxed);
    g_last_video_decode_ms.store(0, std::memory_order_release);
    g_last_3d_output_ms.store(0, std::memory_order_release);
    g_diag_video_logged_until_ms.store(0, std::memory_order_release);
    g_flight_last_bh_mode.store(-1, std::memory_order_release);
    g_video_frames_since_decode.store(0, std::memory_order_relaxed);
    RecordEotfFlightEvent("Swapchain/Device reset");
    ResetPreUiShotTracking();
    g_gpu.running_prefg.store(false, std::memory_order_release);
    g_gpu.running_preui_eotf.store(false, std::memory_order_release);
#endif

    {
        std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
        g_blended_pipelines.clear();
        g_ui_hash_pipelines.clear();
        g_output_hash_pipelines.clear();
        g_compute_pipelines.clear();
#if WUWA_INCLUDE_EOTF
        g_video_hash_pipelines.clear();
#endif
        g_pipe_cache_epoch.fetch_add(1, std::memory_order_release);
    }

#if WUWA_INCLUDE_EOTF
    {
        std::unique_lock<std::shared_mutex> rlock(g_res_mutex);
        g_fullres_resources.clear();
        g_rtv_to_res.clear();
        g_res_to_views.clear();
        g_swapchain_backbuffers.clear();
        g_view_cache_epoch.fetch_add(1, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        g_det.ResetAllLocked();
    }
#endif

    std::unordered_map<uint64_t, NativeBloomClones> old_native;
    {
        std::unique_lock<std::shared_mutex> nlock(g_native_bloom_mutex);
        old_native.swap(g_native_bloom_psos);
        g_native_bloom_fast_handle.store(0, std::memory_order_release);
    }
    g_native_bloom_idle_presents.store(0, std::memory_order_relaxed);
    g_native_bloom_last_hash.store(0, std::memory_order_relaxed);
    g_native_bloom_blend_scale_state.store(0, std::memory_order_release);
    g_native_bloom_used_this_frame.store(false, std::memory_order_relaxed);
    g_native_bloom_used_display.store(false, std::memory_order_relaxed);
    for (const auto &kv : old_native) {
        for (int v = 0; v < 4; ++v) {
            if (kv.second.variants[v].handle)
                dev->destroy_pipeline(kv.second.variants[v]);
        }
        for (int v = 0; v < 5; ++v) {
            if (kv.second.scaled_variants[v].handle)
                dev->destroy_pipeline(kv.second.scaled_variants[v]);
        }
    }
}

void ReleaseIdleResolutionTexturesIfNeeded(command_queue *queue, device *dev) {
    (void)queue;
    // Wait >= 15.0s of continuous wall-clock idle before reclaiming resolution textures so
    // toggling HDR Boost / Glare OFF->ON is instant, stutter-free, and immune to 2x-6x FG
    // in-flight worker-thread CL hazards. Never clear shared target_srv/uav caches while the
    // sibling stage is still active.
    constexpr auto kIdleReclaimDelay = std::chrono::milliseconds(15000);
    const auto now = std::chrono::steady_clock::now();
    const bool need_glare = BloomActive();
#if WUWA_INCLUDE_EOTF
    const bool need_eotf = EotfActive();
#else
    constexpr bool need_eotf = false;
#endif
    std::lock_guard<std::mutex> glock(g_gpu_mutex);

    const bool has_glare = (g_gpu.mip_width != 0 || g_gpu.io_cache[0].width != 0 || g_gpu.io_cache[1].width != 0);
    if (need_glare || !has_glare) {
        g_gpu.glare_idle_timer_armed = false;
    } else if (!g_gpu.glare_idle_timer_armed) {
        g_gpu.glare_idle_since = now;
        g_gpu.glare_idle_timer_armed = true;
    } else if ((now - g_gpu.glare_idle_since) >= kIdleReclaimDelay) {
        DestroyGlareResolutionTexturesLocked(dev, true, /*clear_shared_view_cache=*/!need_eotf);
    }

#if WUWA_INCLUDE_EOTF
    const bool has_eotf = (g_gpu.eotf_res_w != 0 || g_gpu.eotf_io.width != 0 ||
                           g_gpu.eotf_io.shot_backup.valid() ||
                           g_gpu.eotf_io.inv_src.valid() || g_gpu.eotf_io.inv_out.valid() ||
                           g_gpu.hud_measure_copy.valid());
    if (need_eotf || !has_eotf) {
        g_gpu.eotf_idle_timer_armed = false;
    } else if (!g_gpu.eotf_idle_timer_armed) {
        g_gpu.eotf_idle_since = now;
        g_gpu.eotf_idle_timer_armed = true;
    } else if ((now - g_gpu.eotf_idle_since) >= kIdleReclaimDelay) {
        DestroyEotfResolutionTexturesLocked(dev, true, /*clear_shared_view_cache=*/!need_glare);
    }
#endif
}

#if WUWA_INCLUDE_EOTF
void PollEotfTelemetryOnPresentLocked(command_queue *queue, device *dev, bool native_eof_tick) {
    if (dev && queue && IsD3D12Device(dev)) {
        if (QueueFenceState *pqf = GetOrCreateQueueFenceLocked(dev, queue))
            g_gpu.last_present_queue_token = pqf->token;
        if (g_gpu.any_post_submit_pending.load(std::memory_order_acquire))
            StampPendingPostSubmitFencesLocked(dev, 0);
    }
    ReapRetiredGpuObjectsOnPresentLocked(queue, dev, native_eof_tick);

    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - g_gpu.eotf_start_time).count());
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
#endif

void OnPresent(command_queue *queue, swapchain *sc, const rect *, const rect *, uint32_t, const rect *) {
    if (!queue || !sc) return;
    device *dev = sc->get_device();
    if (!IsD3D12Device(dev)) return;

    effect_runtime *rt = g_runtime.load(std::memory_order_acquire);
    swapchain *primary_sc = g_primary_swapchain.load(std::memory_order_acquire);
    if (primary_sc != nullptr) {
        if (sc != primary_sc)
            return;
    } else {
        if (rt && sc->get_hwnd() != rt->get_hwnd()) return;
        void *main_hwnd = g_main_hwnd.load(std::memory_order_acquire);
        if (!rt && main_hwnd && sc->get_hwnd() && sc->get_hwnd() != main_hwnd) return;
        if (sc->get_back_buffer_count() > 0) {
            const resource bb0 = sc->get_back_buffer(0);
            if (bb0.handle) {
                const resource_desc bd = dev->get_resource_desc(bb0);
                if (bd.texture.width < 640u || bd.texture.height < 360u)
                    return;
            }
        }
        g_primary_swapchain.store(sc, std::memory_order_release);
        if (void *h = sc->get_hwnd())
            g_main_hwnd.store(h, std::memory_order_release);
    }

    g_primary_device.store(dev, std::memory_order_release);
    g_queue.store(queue, std::memory_order_release);

    UpdateBackbufferInfoFromSwapchain(sc);
    ReleaseIdleResolutionTexturesIfNeeded(queue, dev);

    if (YieldedToUnified()) {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        ReapRetiredGpuObjectsOnPresentLocked(queue, dev, true);
        return;
    }

    const resource bb = sc->get_current_back_buffer();
    const format bb_fmt = static_cast<format>(g_gpu.bb_format.load(std::memory_order_relaxed));

    // ---- Stage 2 Present fallback bookkeeping ----
    if (g_native_bloom_used_this_frame.exchange(false, std::memory_order_relaxed)) {
        g_native_bloom_idle_presents.store(0, std::memory_order_relaxed);
        g_native_bloom_used_display.store(true, std::memory_order_relaxed);
    } else {
        int idle = g_native_bloom_idle_presents.load(std::memory_order_relaxed);
        if (idle < 1000)
            g_native_bloom_idle_presents.store(++idle, std::memory_order_relaxed);
        if (idle >= kPresentFallbackDebounceFrames)
            g_native_bloom_used_display.store(false, std::memory_order_relaxed);
    }

    const bool ran_bloom_before_present = g_bloom_ran_since_present.exchange(false, std::memory_order_acq_rel);
    const bool ran_prefg_bloom          = g_ran_prefg_bloom_this_frame.exchange(false, std::memory_order_acq_rel);

#if !WUWA_INCLUDE_EOTF
    (void)ran_prefg_bloom;
    if (g_saw_3d_bloom_since_present.exchange(false, std::memory_order_acq_rel)) {
        g_presents_without_3d_bloom.store(0, std::memory_order_relaxed);
    } else {
        int no_3d = g_presents_without_3d_bloom.load(std::memory_order_relaxed);
        if (no_3d < 1000)
            g_presents_without_3d_bloom.store(++no_3d, std::memory_order_relaxed);
        if (no_3d >= kPresentFallbackDebounceFrames) {
            g_saw_3d_bloom_this_frame.store(false, std::memory_order_release);
            g_frame_scene_res.store(0, std::memory_order_release);
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
        }
    }
    const bool saw_3d_bloom = g_saw_3d_bloom_this_frame.load(std::memory_order_acquire);
    const bool saw_ui = g_saw_ui_this_frame.exchange(false, std::memory_order_acq_rel);
    if (!saw_3d_bloom)
        g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
    (void)saw_ui;

    bool stage2_fallback_eligible = false;
    if (ran_bloom_before_present) {
        g_pre_ui_seen_in_session.store(true, std::memory_order_relaxed);
        g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
    } else if (BloomActive()) {
        bool debounce_ok = true;
        if (g_pre_ui_seen_in_session.load(std::memory_order_relaxed)) {
            int missed = g_missed_pre_ui_presents.load(std::memory_order_relaxed);
            if (missed < 1000)
                g_missed_pre_ui_presents.store(++missed, std::memory_order_relaxed);
            debounce_ok = (missed >= kPresentFallbackDebounceFrames);
        } else {
            g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
        }
        if (debounce_ok) {
            if (g_strict_3d_only_fast.load(std::memory_order_acquire) && !saw_3d_bloom)
                SetBloomHookPath(5);
            else
                stage2_fallback_eligible = true;
        }
    }

    {
        const bool native_eof_tick = ran_bloom_before_present || !BloomActive() || !g_pre_ui_seen_in_session.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        ReapRetiredGpuObjectsOnPresentLocked(queue, dev, native_eof_tick);
    }
    if (stage2_fallback_eligible && bb.handle) {
        if (command_list *cmd = queue->get_immediate_command_list()) {
            ScopedAddonDispatch guard;
            if (RunBloomOnTarget(cmd, queue, dev, bb, bb_fmt, resource_usage::present,
                                 /*is_pre_ui=*/false, /*is_renodx_preui_intermediate=*/false)) {
                queue->flush_immediate_command_list();
                SetBloomHookPath(4);
            }
        }
    }
#else
    g_gpu.present_count_win.fetch_add(1, std::memory_order_relaxed);

    // ---- Stage 3 Pre-FG detector frame advance, Stage 2 Present fallback, clean screenshot restore & Standard fallback ----
    const int timing = g_eotf_hook_timing_fast.load(std::memory_order_acquire);
    const bool diag_on = IsEotfDiagLogActive();
    const bool eotf_paused = EotfPausedForStandalone();
    const bool eotf_active_now = !eotf_paused && EotfActive();
    const bool enhanced_barriers_now = g_enhanced_barriers_detected.load(std::memory_order_acquire);
    bool use_standard = false;
    bool was_prefg = false;
    bool was_fullframe_boost = false;
    bool need_postui_bb_measure = false;
    bool prefg_active_ring = false;
    bool native_eof_tick = true;
    bool evicted_clean_shot = false;
    uint32_t diag_promoted_n = 0;
    {
        std::lock_guard<std::mutex> dlock(g_det.mutex);
        if (!eotf_active_now || timing == 1 || enhanced_barriers_now) {
            // Do NOT advance Pre-FG fallback / cadence counters while EOTF is OFF, paused, or in Standard mode,
            // preserving locked_ring & learned_handoffs_per_frame for instant stutter-free re-enable.
            use_standard = eotf_active_now && (timing == 1 || enhanced_barriers_now);
            was_prefg = false;
            was_fullframe_boost = false;
            g_det.allow_standard_fallback = use_standard;
            g_gpu.running_prefg.store(false, std::memory_order_release);
            g_gpu.running_preui_eotf.store(false, std::memory_order_release);
            g_ran_pre_ui_eotf_this_frame.store(false, std::memory_order_release);
            g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
            g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
            g_need_postui_hud_measure.store(false, std::memory_order_release);
            if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                g_hud_apl_clear_pending.store(true, std::memory_order_release);
            if (!g_det.boosted_resources.empty() || !g_det.ring_slots.empty() ||
                !g_det.boosted_backbuffers.empty()) {
                g_det.boosted_resources.clear();
                g_det.RefreshBoostedFastLocked();
                g_det.boosted_backbuffers.clear();
                g_det.has_boosted_backbuffers.store(false, std::memory_order_relaxed);
                g_det.ResetMultiHandoffLocked(true);
            }
            evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
            prefg_active_ring = false;
            native_eof_tick = true;
        } else {
            const auto adv = g_det.AdvanceOnPresentLocked(
                /*use_executed_set=*/true,
                timing,
                GetEotfSteadyNowMs(),
                diag_on,
                "WuWa_GlareBloom_EOTF",
                bb.handle);
            evicted_clean_shot = std::exchange(g_det.evicted_clean_shot_slot, false);
            diag_promoted_n = adv.promoted_handoffs_n;
            if (diag_promoted_n != 0)
                RecordEotfFlightEvent("OnPresent learned handoffs_per_frame=%u (timing=%d)", diag_promoted_n, timing);
            if (adv.split_cl_boosted_partial) {
                const uint64_t now_s = GetEotfSteadyNowMs();
                const uint64_t prev_s = g_flight_last_split_ms.load(std::memory_order_relaxed);
                if (prev_s == 0 || (now_s >= prev_s && (now_s - prev_s) >= 250ull)) {
                    g_flight_last_split_ms.store(now_s, std::memory_order_relaxed);
                    RecordEotfFlightEvent("Split-CL partial boosted slot guarded (timing=%d)", timing);
                }
            }
            was_fullframe_boost = g_det.last_boost_was_fullframe;

            const bool ran_preui_eotf = g_ran_pre_ui_eotf_this_frame.exchange(false, std::memory_order_acq_rel);
            if (timing == 2) {
                // Before HUD (3D World Only): EOTF Boost runs on the 3D buffer while 1/1 menus and
                // full-screen pre-rendered videos auto-boost Post-UI (via Handoff #N with FG, or Standard Present catch-up/without FG).
                use_standard = false;
                was_prefg = false;
                g_det.allow_standard_fallback = false;
                g_gpu.running_prefg.store(false, std::memory_order_release);
                const bool ring_owns = g_det.ring_owns_preui_eotf.load(std::memory_order_acquire);
                if (ran_preui_eotf) {
                    g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
                    g_gpu.running_preui_eotf.store(true, std::memory_order_release);
                    if (!ring_owns &&
                        g_need_postui_hud_measure.exchange(false, std::memory_order_acq_rel))
                        need_postui_bb_measure = true;
                } else if (adv.catchup_boost_this_present || (!ring_owns && IsPureFullscreenVideoActive())) {
                    use_standard = true;
                    NoteBeforeHudFlightMode(3, adv.catchup_boost_this_present ? "Present catchup" : "No-ring video");
                    g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
                    g_gpu.running_preui_eotf.store(true, std::memory_order_release);
                    g_need_postui_hud_measure.store(false, std::memory_order_release);
                    if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                        g_hud_apl_clear_pending.store(true, std::memory_order_release);
                } else {
                    int idle = g_preui_eotf_idle_presents.load(std::memory_order_relaxed);
                    if (idle < 1000)
                        g_preui_eotf_idle_presents.store(++idle, std::memory_order_relaxed);
                    if (idle >= 24) {
                        g_gpu.running_preui_eotf.store(false, std::memory_order_release);
                        g_need_postui_hud_measure.store(false, std::memory_order_release);
                        if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                            g_hud_apl_clear_pending.store(true, std::memory_order_release);
                    } else if (!ring_owns &&
                               g_need_postui_hud_measure.exchange(false, std::memory_order_acq_rel)) {
                        need_postui_bb_measure = true;
                    }
                }
            } else {
                g_gpu.running_preui_eotf.store(false, std::memory_order_release);
                g_fp16_preui_boost_hold_frames.store(0, std::memory_order_release);
                g_preui_eotf_idle_presents.store(0, std::memory_order_relaxed);
                g_need_postui_hud_measure.store(false, std::memory_order_release);
                if (!g_hud_apl_cleared.load(std::memory_order_acquire))
                    g_hud_apl_clear_pending.store(true, std::memory_order_release);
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
            }

            prefg_active_ring = !use_standard && !g_det.locked_ring.empty();
            native_eof_tick = !prefg_active_ring || adv.native_eof_observed;
        }
    }
    if (evicted_clean_shot)
        g_shot_ctrl.ReleaseCleanSlotClaim();

    if (native_eof_tick) {
        AdvanceVideoPlaybackFrameCounter();
        if (!eotf_paused) {
            int hold = g_fp16_preui_boost_hold_frames.load(std::memory_order_acquire);
            while (hold > 0 && !g_fp16_preui_boost_hold_frames.compare_exchange_weak(
                       hold, hold - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {}
        }
    }

    {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        PollEotfTelemetryOnPresentLocked(queue, dev, native_eof_tick);
    }

    // Only run OnPresent Stage 2 fallback when Pre-FG / Before-HUD OnBarrier is NOT owning
    // this frame (prevents inverted EOTF->Glare over-bloom, 3x/4x FG generated-frame waste,
    // and Render-vs-Present races on Render-thread Bloom flags).
    const bool prefg_owns_stage2 =
        prefg_active_ring ||
        (!eotf_paused && EotfActive() &&
         (ran_prefg_bloom || was_prefg ||
          g_gpu.running_prefg.load(std::memory_order_acquire) ||
          (timing == 2 && !use_standard && g_gpu.running_preui_eotf.load(std::memory_order_acquire))));

    const bool ring_owns_frame_reset =
        prefg_active_ring &&
        (timing != 2 || g_det.ring_owns_preui_eotf.load(std::memory_order_acquire));

    if (!ring_owns_frame_reset) {
        if (g_saw_3d_bloom_since_present.exchange(false, std::memory_order_acq_rel)) {
            g_presents_without_3d_bloom.store(0, std::memory_order_relaxed);
        } else {
            int no_3d = g_presents_without_3d_bloom.load(std::memory_order_relaxed);
            if (no_3d < 1000)
                g_presents_without_3d_bloom.store(++no_3d, std::memory_order_relaxed);
            if (no_3d >= kPresentFallbackDebounceFrames) {
                g_saw_3d_bloom_this_frame.store(false, std::memory_order_release);
                g_frame_scene_res.store(0, std::memory_order_release);
                g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
            }
        }
        g_saw_ui_this_frame.store(false, std::memory_order_release);
        if (!g_saw_3d_bloom_this_frame.load(std::memory_order_acquire))
            g_ran_pre_ui_this_frame.store(false, std::memory_order_release);
    } else {
        // Consume the per-present indicator cleanly without clobbering Render-thread Bloom state
        g_saw_3d_bloom_since_present.store(false, std::memory_order_relaxed);
        g_presents_without_3d_bloom.store(0, std::memory_order_relaxed);
    }

    bool stage2_fallback_eligible = false;
    if (ran_bloom_before_present) {
        g_pre_ui_seen_in_session.store(true, std::memory_order_relaxed);
        g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
    } else if (ran_prefg_bloom) {
        g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
    } else if (BloomActive() && !prefg_owns_stage2) {
        bool debounce_ok = true;
        if (g_pre_ui_seen_in_session.load(std::memory_order_relaxed)) {
            int missed = g_missed_pre_ui_presents.load(std::memory_order_relaxed);
            if (missed < 1000)
                g_missed_pre_ui_presents.store(++missed, std::memory_order_relaxed);
            debounce_ok = (missed >= kPresentFallbackDebounceFrames);
        } else {
            g_missed_pre_ui_presents.store(0, std::memory_order_relaxed);
        }
        if (debounce_ok) {
            const bool saw_3d_bloom = g_saw_3d_bloom_this_frame.load(std::memory_order_acquire);
            if (g_strict_3d_only_fast.load(std::memory_order_acquire) &&
                (!saw_3d_bloom || IsPureFullscreenVideoActive()))
                SetBloomHookPath(5);
            else
                stage2_fallback_eligible = true;
        }
    }

    if (stage2_fallback_eligible && !prefg_owns_stage2 && bb.handle) {
        if (command_list *cmd = queue->get_immediate_command_list()) {
            ScopedAddonDispatch guard;
            if (RunBloomOnTarget(cmd, queue, dev, bb, bb_fmt, resource_usage::present,
                                 /*is_pre_ui=*/false, /*is_renodx_preui_intermediate=*/false)) {
                queue->flush_immediate_command_list();
                SetBloomHookPath(4);
            }
        }
    }
    if (eotf_paused)
        return;
    if (diag_on && diag_promoted_n != 0) {
        char msg[192] = {};
        std::snprintf(msg, sizeof(msg),
            "WuWa_GlareBloom_EOTF [diag]: Learned multi-handoff count=%u per native frame",
            diag_promoted_n);
        reshade::log::message(reshade::log::level::info, msg);
    }

    if (!bb.handle) return;

    // Clean ReShade screenshot capture: keeps RenoDX + WuWa glare + HUD, strips EOTF boost.
    // Detects KeyScreenshot on Present P_a BEFORE runtime::on_present() runs so Pre-FG / Before-HUD
    // modes suppress ReShade's immediate boosted P_b capture and save an untouched native frame on P_clean.
    const bool before_hud_3d_active =
        (timing == 2) && !was_fullframe_boost && !use_standard && EotfActive() &&
        g_gpu.running_preui_eotf.load(std::memory_order_acquire);
    const bool ring_owns_now = g_det.ring_owns_preui_eotf.load(std::memory_order_acquire);
    if ((eotf_paused || timing != 2 || ring_owns_now || g_enhanced_barriers_detected.load(std::memory_order_acquire)) &&
        g_has_preui_shot_state.exchange(false, std::memory_order_acq_rel)) {
        ResetPreUiShotTracking();
    }
    bool armed_this_present = false;

    if (rt && EotfActive() && (g_shot_ctrl.CanArmNewCapture() || g_shot_ctrl.IsWaitingForClean())) {
        bool excl_shot = true;
        {
            std::lock_guard<std::mutex> lock(g_cfg_mutex);
            excl_shot = g_eotf_cfg.exclude_from_screenshots;
        }
        if (excl_shot) {
            if (g_shot_ctrl.CanArmNewCapture()) {
                if (g_shot_ctrl.IsHotkeyPressedCached(rt)) {
                    armed_this_present = true;
                    const bool defer_eligible =
                        !use_standard && (was_prefg || timing == 2);
                    if (defer_eligible) {
                        {
                            std::lock_guard<std::mutex> glock(g_gpu_mutex);
                            g_gpu.eotf_io.slot_valid[0] = false;
                            g_gpu.eotf_io.slot_valid[1] = false;
                            g_gpu.eotf_io.last_captured_slot = -1;
                        }
                        {
                            std::lock_guard<std::mutex> dlock(g_det.mutex);
                            for (auto &kv : g_det.ring_slots)
                                kv.second.clean_for_screenshot = false;
                        }
                        g_preui_clean_exec_ready.store(false, std::memory_order_release);
                        {
                            std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
                            g_preui_clean_shot_bbs.clear();
                        }
                        g_shot_ctrl.ArmDeferred(OnSuppressScreenshotOverlay);
                    } else {
                        g_shot_ctrl.ArmImmediateStandardChecked(OnSuppressScreenshotOverlay);
                    }
                }
            } else if (g_shot_ctrl.IsWaitingForClean()) {
                if (g_shot_ctrl.IsHotkeyPressedCached(rt)) {
                    g_shot_ctrl.SuppressDuplicatePressPa(OnSuppressScreenshotOverlay);
                }
            }
        }
    }

    auto find_clean_slot_locked = [&](const resource_desc &bb_desc, command_queue *target_q) -> int {
        const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
        if (g_gpu.eotf_io.width != bb_desc.texture.width ||
            g_gpu.eotf_io.height != bb_desc.texture.height ||
            g_gpu.eotf_io.fmt != bb_norm)
            return -1;
        const int newest = g_gpu.eotf_io.last_captured_slot;
        if (newest != 0 && newest != 1)
            return -1;
        uint64_t target_tok = 0;
        if (target_q && IsD3D12Device(dev)) {
            if (QueueFenceState *tqf = GetOrCreateQueueFenceLocked(dev, target_q))
                target_tok = tqf->token;
        }
        auto slot_ready = [&](int s) -> bool {
            if (!g_gpu.eotf_io.slot_valid[s])
                return false;
            const uint64_t stok = g_gpu.eotf_io.slot_fence_token[s];
            if (stok == 0 || (target_tok != 0 && stok == target_tok))
                return true;
            if (g_gpu.eotf_io.slot_needs_post_signal[s])
                StampPendingPostSubmitFencesLocked(dev, stok);
            if (g_gpu.eotf_io.slot_needs_post_signal[s])
                return false;
            return IsQueueFenceCompletedLocked(dev, stok, g_gpu.eotf_io.slot_fence_val[s]);
        };
        const int older = newest ^ 1;
        if (slot_ready(newest))
            return newest;
        if (slot_ready(older))
            return older;
        return -1;
    };

    auto run_inverse_strip = [&](command_queue *target_q, const resource_desc &bb_desc,
                                 const EotfConfig &cfg_snap, float eff_rolloff) -> bool {
        if (!cfg_snap.enable_eotf_boost ||
            bb_desc.texture.width == 0 || bb_desc.texture.height == 0 ||
            !IsSwapchainHdrFormat(bb_desc.texture.format))
            return false;
        const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
        const int eff_mode = ResolveEffectiveEotfInputMode(bb_desc.texture.format, cfg_snap.hdr_input_mode);
        if (eff_mode >= 2)
            return false;
        command_list *imm = target_q ? target_q->get_immediate_command_list() : nullptr;
        if (!imm)
            return false;

        {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            if (!g_gpu.st_inv_shot.pipe.handle ||
                !g_gpu.tex_apl.res.handle ||
                !g_gpu.tex_boost_params.res.handle ||
                !g_gpu.tex_pq_frame_nits.res.handle)
                return false;
            if (!IsForeignWriterIdleForImmediateLocked(dev, target_q))
                return false;

            // W4-5 & W2-5: Dedicated lazy inv_src / inv_out matching bb_norm so inverse strip works even
            // when eotf_io.fmt != bb_norm (e.g. FP16 proxy ring on PQ swapchain) and never clobbers eotf_io.src[0].
            if (!g_gpu.eotf_io.inv_src.valid() ||
                g_gpu.eotf_io.inv_src.width != bb_desc.texture.width ||
                g_gpu.eotf_io.inv_src.height != bb_desc.texture.height ||
                g_gpu.eotf_io.inv_src.fmt != bb_norm ||
                !g_gpu.eotf_io.inv_out.valid() ||
                g_gpu.eotf_io.inv_out.width != bb_desc.texture.width ||
                g_gpu.eotf_io.inv_out.height != bb_desc.texture.height ||
                g_gpu.eotf_io.inv_out.fmt != bb_norm) {
                RetireTexLocked(dev, g_gpu.eotf_io.inv_src, true);
                RetireTexLocked(dev, g_gpu.eotf_io.inv_out, true);
                const bool ok_inv =
                    CreateTex(dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                              resource_usage::shader_resource | resource_usage::copy_dest | resource_usage::copy_source,
                              resource_usage::shader_resource, true, false,
                              g_gpu.eotf_io.inv_src, "FO32_InvSrc") &&
                    CreateTex(dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                              resource_usage::unordered_access | resource_usage::copy_source,
                              resource_usage::unordered_access, false, true,
                              g_gpu.eotf_io.inv_out, "FO32_InvOut");
                if (!ok_inv) {
                    RetireTexLocked(dev, g_gpu.eotf_io.inv_src, true);
                    RetireTexLocked(dev, g_gpu.eotf_io.inv_out, true);
                    return false;
                }
            }

            ScopedAddonDispatch guard;
            const resource in_res[2] = { bb, g_gpu.eotf_io.inv_src.res };
            const resource_usage in_old[2] = { resource_usage::present, resource_usage::shader_resource };
            const resource_usage in_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
            EmitSafeBarriers(imm, 2, in_res, in_old, in_mid);
            imm->copy_resource(bb, g_gpu.eotf_io.inv_src.res);
            const resource_usage in_done[2] = { resource_usage::present, resource_usage::shader_resource };
            EmitSafeBarriers(imm, 2, in_res, in_mid, in_done);

            const resource meta_res[3] = {
                g_gpu.tex_apl.res, g_gpu.tex_boost_params.res, g_gpu.tex_pq_frame_nits.res
            };
            const resource_usage u_uav[3] = {
                resource_usage::unordered_access, resource_usage::unordered_access, resource_usage::unordered_access
            };
            const resource_usage u_srv[3] = {
                resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource
            };
            EmitSafeBarriers(imm, 3, meta_res, u_uav, u_srv);

            const uint32_t elapsed_tenth_ms = fo32_runtime::GetMeasurementClockTenthMs();
            const EotfAddonCB cb = BuildEotfAddonCB(bb_desc.texture.width, bb_desc.texture.height,
                                                    cfg_snap, eff_rolloff, eff_mode, elapsed_tenth_ms);
            const sampler smps[2] = { g_gpu.smp_point, g_gpu.smp_linear };
            const resource_view srvs[4] = {
                g_gpu.eotf_io.inv_src.srv, g_gpu.tex_apl.srv, g_gpu.tex_boost_params.srv, g_gpu.tex_pq_frame_nits.srv
            };
            const resource_view uavs[1] = { g_gpu.eotf_io.inv_out.uav };
            DispatchEotfStage(imm, g_gpu.st_inv_shot, cb, srvs, 4, uavs, 1, smps,
                              (cb.BufferWidth + 15u) / 16u, (cb.BufferHeight + 15u) / 16u, 1);

            EmitSafeBarriers(imm, 3, meta_res, u_srv, u_uav);

            const resource out_res[2] = { g_gpu.eotf_io.inv_out.res, bb };
            const resource_usage out_old[2] = { resource_usage::unordered_access, resource_usage::present };
            const resource_usage out_mid[2] = { resource_usage::copy_source, resource_usage::copy_dest };
            EmitSafeBarriers(imm, 2, out_res, out_old, out_mid);
            imm->copy_resource(g_gpu.eotf_io.inv_out.res, bb);
            const resource_usage out_done[2] = { resource_usage::unordered_access, resource_usage::present };
            EmitSafeBarriers(imm, 2, out_res, out_mid, out_done);
        }

        target_q->flush_immediate_command_list();
        {
            std::lock_guard<std::mutex> glock(g_gpu_mutex);
            uint64_t f_tok = 0, f_val = 0;
            if (SignalQueueFenceLocked(dev, target_q, f_tok, f_val)) {
                g_gpu.last_writer_queue_token = f_tok;
                g_gpu.last_writer_fence_val   = f_val;
                g_gpu.last_writer_needs_post_signal = false;
                UpdateAnyPostSubmitPendingLocked();
            }
        }
        return true;
    };

    // Prune presented swapchain backbuffers from g_preui_boosted_bbs on every non-waiting Present
    // so recycled backbuffers never linger as stale boosted handles across swapchain cycles.
    if (armed_this_present || !g_shot_ctrl.IsWaitingForClean()) {
        std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
        g_preui_boosted_bbs.erase(bb.handle);
        if (!g_shot_ctrl.IsCaptureActive())
            g_preui_clean_shot_bbs.erase(bb.handle);
    }

    if (!armed_this_present && g_shot_ctrl.IsWaitingForClean()) {
        if (!rt) {
            g_preui_clean_exec_ready.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
                g_preui_clean_shot_bbs.clear();
                g_preui_boosted_bbs.erase(bb.handle);
            }
            g_shot_ctrl.CompleteCapture();
        } else {
            EotfConfig cfg_snap;
            float eff_rolloff = fo32_runtime::kMonitorDefaultRollOffNits;
            {
                std::lock_guard<std::mutex> lock(g_cfg_mutex);
                cfg_snap = g_eotf_cfg;
                eff_rolloff = EffectiveEotfRollOffNitsLocked();
            }
            const resource_desc bb_desc = dev->get_resource_desc(bb);
            const format bb_norm = NormalizeColorViewFormat(bb_desc.texture.format);
            command_queue *shot_q = rt->get_command_queue() ? rt->get_command_queue() : queue;
            int chosen_slot = -1;
            bool io_fmt_mismatch = false;
            {
                std::lock_guard<std::mutex> glock(g_gpu_mutex);
                chosen_slot = find_clean_slot_locked(bb_desc, shot_q);
                io_fmt_mismatch = !before_hud_3d_active &&
                                  (g_gpu.eotf_io.fmt != format::unknown && g_gpu.eotf_io.fmt != bb_norm);
            }

            // 1x Native FP16 PreUI fallback (when no Pre-FG ring owns Before HUD):
            // verify this exact swapchain backbuffer is NOT a pipelined boosted frame from Frame N.
            bool clean_fp16_bb_ready = false;
            if (chosen_slot < 0 && before_hud_3d_active && !ring_owns_now) {
                std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
                if (g_preui_boosted_bbs.erase(bb.handle) > 0) {
                    clean_fp16_bb_ready = false;
                } else if (g_preui_clean_shot_bbs.erase(bb.handle) > 0) {
                    clean_fp16_bb_ready = true;
                    g_preui_clean_exec_ready.store(false, std::memory_order_release);
                } else if (g_preui_clean_exec_ready.exchange(false, std::memory_order_acq_rel)) {
                    clean_fp16_bb_ready = true;
                }
            } else {
                std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
                g_preui_boosted_bbs.erase(bb.handle);
            }

            const int waited = g_shot_ctrl.wait_presents.fetch_add(1, std::memory_order_acq_rel) + 1;
            const bool timed_out = (waited >= fo32_runtime::DeferredScreenshotController::kMaxWaitPresents);

            if (chosen_slot >= 0 || clean_fp16_bb_ready || timed_out || use_standard || io_fmt_mismatch) {
                const bool any_fx = fo32_runtime::HasActiveFxTechniques(rt);
                const bool save_before = fo32_runtime::ReadReShadeScreenshotBool(rt, "SaveBeforeShot", false);
                const bool save_overlay = fo32_runtime::ReadReShadeScreenshotBool(rt, "SaveOverlayShot", false);
                const bool want_overlay = save_overlay && g_shot_ctrl.overlay_open.load(std::memory_order_acquire);
                bool backed_up_boosted = false;
                bool backed_up_inv_src = false;

                if (chosen_slot >= 0) {
                    bool flushed_copy = false;
                    {
                        std::lock_guard<std::mutex> glock(g_gpu_mutex);
                        if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                            ScopedAddonDispatch guard;
                            // Isolate boosted backup in a Present-thread-only texture so render-thread OnBarrier
                            // can never clobber it, and never overwrite cur_bb after draw_gui() when want_overlay.
                            bool can_backup = !any_fx && !want_overlay;
                            if (can_backup &&
                                (!g_gpu.eotf_io.shot_backup.valid() ||
                                 g_gpu.eotf_io.shot_backup.width != bb_desc.texture.width ||
                                 g_gpu.eotf_io.shot_backup.height != bb_desc.texture.height ||
                                 g_gpu.eotf_io.shot_backup.fmt != bb_norm)) {
                                RetireTexLocked(dev, g_gpu.eotf_io.shot_backup, true);
                                can_backup = CreateTex(
                                    dev, bb_desc.texture.width, bb_desc.texture.height, bb_norm,
                                    resource_usage::copy_dest | resource_usage::copy_source,
                                    resource_usage::copy_source, false, false,
                                    g_gpu.eotf_io.shot_backup, "FO32_ShotBackup");
                            }
                            if (can_backup && g_gpu.eotf_io.shot_backup.valid()) {
                                EmitSafeBarrierPair(imm,
                                    bb, resource_usage::present, resource_usage::copy_source,
                                    g_gpu.eotf_io.shot_backup.res, resource_usage::copy_source, resource_usage::copy_dest);
                                imm->copy_resource(bb, g_gpu.eotf_io.shot_backup.res);
                                const resource b_res[3] = {
                                    bb, g_gpu.eotf_io.shot_backup.res, g_gpu.eotf_io.src[chosen_slot].res
                                };
                                const resource_usage b_old[3] = {
                                    resource_usage::copy_source, resource_usage::copy_dest, resource_usage::shader_resource
                                };
                                const resource_usage b_new[3] = {
                                    resource_usage::copy_dest, resource_usage::copy_source, resource_usage::copy_source
                                };
                                EmitSafeBarriers(imm, 3, b_res, b_old, b_new);
                                backed_up_boosted = true;
                            } else {
                                EmitSafeBarrierPair(imm,
                                    g_gpu.eotf_io.src[chosen_slot].res, resource_usage::shader_resource, resource_usage::copy_source,
                                    bb, resource_usage::present, resource_usage::copy_dest);
                            }
                            imm->copy_resource(g_gpu.eotf_io.src[chosen_slot].res, bb);
                            EmitSafeBarrierPair(imm,
                                g_gpu.eotf_io.src[chosen_slot].res, resource_usage::copy_source, resource_usage::shader_resource,
                                bb, resource_usage::copy_dest, resource_usage::present);
                            flushed_copy = true;
                        }
                    }
                    if (flushed_copy) {
                        shot_q->flush_immediate_command_list();
                        std::lock_guard<std::mutex> glock(g_gpu_mutex);
                        uint64_t f_tok = 0, f_val = 0;
                        if (SignalQueueFenceLocked(dev, shot_q, f_tok, f_val)) {
                            g_gpu.eotf_io.slot_reader_token[chosen_slot] = f_tok;
                            g_gpu.eotf_io.slot_reader_val[chosen_slot]   = f_val;
                        }
                        g_gpu.eotf_io.slot_valid[0] = false;
                        g_gpu.eotf_io.slot_valid[1] = false;
                        g_gpu.eotf_io.slot_needs_post_signal[0] = false;
                        g_gpu.eotf_io.slot_needs_post_signal[1] = false;
                        g_gpu.eotf_io.last_captured_slot = -1;
                        UpdateAnyPostSubmitPendingLocked();
                    } else {
                        std::lock_guard<std::mutex> glock(g_gpu_mutex);
                        g_gpu.eotf_io.slot_valid[0] = false;
                        g_gpu.eotf_io.slot_valid[1] = false;
                        g_gpu.eotf_io.slot_needs_post_signal[0] = false;
                        g_gpu.eotf_io.slot_needs_post_signal[1] = false;
                        g_gpu.eotf_io.last_captured_slot = -1;
                        UpdateAnyPostSubmitPendingLocked();
                    }
                } else if (!clean_fp16_bb_ready && !use_standard && !before_hud_3d_active) {
                    // Timeout / format-mismatch inverse fallback in full-frame mode only
                    // (never darken unboosted HUD in Before-HUD 3D mode)
                    const bool inv_ok = run_inverse_strip(shot_q, bb_desc, cfg_snap, eff_rolloff);
                    if (!inv_ok && !timed_out)
                        return;
                    if (inv_ok && !any_fx && !want_overlay)
                        backed_up_inv_src = true;
                }

                g_shot_ctrl.BeginShotSequence(rt);
                char post_buf[48] = {};
                if (!any_fx) {
                    {
                        ScopedAddonDispatch guard;
                        rt->save_screenshot(g_shot_ctrl.FormatDeferredPostfix(nullptr, post_buf, sizeof(post_buf)));
                    }
                    if (want_overlay) {
                        g_shot_ctrl.pending_overlay_shot.store(true, std::memory_order_release);
                        g_shot_ctrl.SetHideCursorOnNextOverlay(true, OnSuppressScreenshotOverlay);
                    } else if (backed_up_boosted) {
                        bool need_flush = false;
                        {
                            std::lock_guard<std::mutex> glock(g_gpu_mutex);
                            if (g_gpu.eotf_io.shot_backup.valid() &&
                                g_gpu.eotf_io.shot_backup.width == bb_desc.texture.width &&
                                g_gpu.eotf_io.shot_backup.height == bb_desc.texture.height &&
                                g_gpu.eotf_io.shot_backup.fmt == bb_norm) {
                                if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                                    ScopedAddonDispatch guard;
                                    EmitSafeBarrier(imm, bb, resource_usage::present, resource_usage::copy_dest);
                                    imm->copy_resource(g_gpu.eotf_io.shot_backup.res, bb);
                                    EmitSafeBarrier(imm, bb, resource_usage::copy_dest, resource_usage::present);
                                    need_flush = true;
                                }
                            }
                        }
                        if (need_flush)
                            shot_q->flush_immediate_command_list();
                    } else if (backed_up_inv_src) {
                        bool need_flush = false;
                        {
                            std::lock_guard<std::mutex> glock(g_gpu_mutex);
                            if (g_gpu.eotf_io.inv_src.valid() &&
                                g_gpu.eotf_io.inv_src.width == bb_desc.texture.width &&
                                g_gpu.eotf_io.inv_src.height == bb_desc.texture.height &&
                                g_gpu.eotf_io.inv_src.fmt == bb_norm) {
                                if (command_list *imm = shot_q ? shot_q->get_immediate_command_list() : nullptr) {
                                    ScopedAddonDispatch guard;
                                    EmitSafeBarrierPair(imm,
                                        g_gpu.eotf_io.inv_src.res, resource_usage::shader_resource, resource_usage::copy_source,
                                        bb, resource_usage::present, resource_usage::copy_dest);
                                    imm->copy_resource(g_gpu.eotf_io.inv_src.res, bb);
                                    EmitSafeBarrierPair(imm,
                                        g_gpu.eotf_io.inv_src.res, resource_usage::copy_source, resource_usage::shader_resource,
                                        bb, resource_usage::copy_dest, resource_usage::present);
                                    need_flush = true;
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
                    if (want_overlay)
                        g_shot_ctrl.SetHideCursorOnNextOverlay(true, OnSuppressScreenshotOverlay);
                }
                g_preui_clean_exec_ready.store(false, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> plock(g_preui_shot_mutex);
                    g_preui_clean_shot_bbs.clear();
                }
                g_shot_ctrl.CompleteCapture();
                return;
            }
            // Still waiting on a generated FG frame or pipelined boosted frame: leave backbuffer untouched (0 flicker).
        }
    } else if (!armed_this_present && g_shot_ctrl.IsImmediateFallback()) {
        g_shot_ctrl.active_this_present_pb.store(true, std::memory_order_release);

        if (was_prefg || (timing == 2 && was_fullframe_boost) || before_hud_3d_active) {
            EotfConfig cfg_snap;
            float eff_rolloff = fo32_runtime::kMonitorDefaultRollOffNits;
            {
                std::lock_guard<std::mutex> lock(g_cfg_mutex);
                cfg_snap = g_eotf_cfg;
                eff_rolloff = EffectiveEotfRollOffNitsLocked();
            }
            const resource_desc bb_desc = dev->get_resource_desc(bb);
            int chosen_slot = -1;
            bool need_flush = false;
            {
                std::lock_guard<std::mutex> glock(g_gpu_mutex);
                chosen_slot = find_clean_slot_locked(bb_desc, queue);
                if (chosen_slot >= 0) {
                    if (command_list *imm = queue->get_immediate_command_list()) {
                        ScopedAddonDispatch guard;
                        EmitSafeBarrierPair(imm,
                            g_gpu.eotf_io.src[chosen_slot].res, resource_usage::shader_resource, resource_usage::copy_source,
                            bb, resource_usage::present, resource_usage::copy_dest);
                        imm->copy_resource(g_gpu.eotf_io.src[chosen_slot].res, bb);
                        EmitSafeBarrierPair(imm,
                            g_gpu.eotf_io.src[chosen_slot].res, resource_usage::copy_source, resource_usage::shader_resource,
                            bb, resource_usage::copy_dest, resource_usage::present);
                        need_flush = true;
                    }
                }
            }
            if (need_flush) {
                queue->flush_immediate_command_list();
                std::lock_guard<std::mutex> glock(g_gpu_mutex);
                uint64_t f_tok = 0, f_val = 0;
                if (SignalQueueFenceLocked(dev, queue, f_tok, f_val)) {
                    g_gpu.eotf_io.slot_reader_token[chosen_slot] = f_tok;
                    g_gpu.eotf_io.slot_reader_val[chosen_slot]   = f_val;
                }
            } else if (chosen_slot < 0 && !before_hud_3d_active) {
                run_inverse_strip(queue, bb_desc, cfg_snap, eff_rolloff);
            }
        }
        return;
    }

    // Only run OnPresent Post-UI HUD APL measurement when Present runs on the same native queue
    // as EOTF worker CLs (1x native non-FG); under 2x-6x FG (Q_game != Q_present), BeforeHudPostUiMeasure
    // measures HUD APL directly on Q_game once the Pre-FG ring locks, avoiding cross-queue contention.
    if (need_postui_bb_measure && bb.handle) {
        const uint64_t present_qkey = GetQueueNativeKey(queue);
        const uint64_t worker_qkey  = g_gpu.last_eotf_worker_qkey.load(std::memory_order_acquire);
        const bool same_native_queue = (worker_qkey == 0 || worker_qkey == present_qkey);
        if (same_native_queue) {
            if (command_list *imm = queue->get_immediate_command_list()) {
                ScopedAddonDispatch guard;
                if (RunHudAplMeasureOnTarget(imm, queue, dev, bb, resource_usage::present, 1u)) {
                    queue->flush_immediate_command_list();
                    std::lock_guard<std::mutex> glock(g_gpu_mutex);
                    uint64_t f_tok = 0, f_val = 0;
                    if (SignalQueueFenceLocked(dev, queue, f_tok, f_val)) {
                        g_gpu.last_writer_queue_token = f_tok;
                        g_gpu.last_writer_fence_val   = f_val;
                        g_gpu.last_writer_needs_post_signal = false;
                        UpdateAnyPostSubmitPendingLocked();
                    }
                }
            }
        }
    }

    if (use_standard && EotfActive()) {
        if (command_list *imm = queue->get_immediate_command_list()) {
            ScopedAddonDispatch guard;
            if (RunEotfOnTarget(imm, queue, dev, bb, resource_usage::present, true, false)) {
                queue->flush_immediate_command_list();
                std::lock_guard<std::mutex> glock(g_gpu_mutex);
                const int imm_src = g_gpu.last_imm_src_slot;
                const int imm_ts  = g_gpu.last_imm_ts_slot;
                g_gpu.last_imm_src_slot = -1;
                g_gpu.last_imm_ts_slot  = -1;
                uint64_t f_tok = 0;
                uint64_t f_val = 0;
                if (SignalQueueFenceLocked(dev, queue, f_tok, f_val)) {
                    g_gpu.last_writer_queue_token = f_tok;
                    g_gpu.last_writer_fence_val   = f_val;
                    g_gpu.last_writer_needs_post_signal = false;
                    if (imm_src >= 0 && imm_src < 2) {
                        g_gpu.eotf_io.slot_fence_token[imm_src]       = f_tok;
                        g_gpu.eotf_io.slot_fence_val[imm_src]         = f_val;
                        g_gpu.eotf_io.slot_needs_post_signal[imm_src] = false;
                    }
                    UpdateAnyPostSubmitPendingLocked();
                    if (imm_ts >= 0 && imm_ts < static_cast<int>(GpuState::kTsSlots)) {
                        g_gpu.ts_fence_token[imm_ts] = f_tok;
                        g_gpu.ts_fence_val[imm_ts]   = f_val;
                        g_gpu.ts_needs_post_signal[imm_ts] = false;
                    }
                } else {
                    if (imm_src >= 0 && imm_src < 2)
                        g_gpu.eotf_io.slot_valid[imm_src] = false;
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
#endif // WUWA_INCLUDE_EOTF
}

#if WUWA_INCLUDE_EOTF
void OnSuppressScreenshotOverlay(effect_runtime *runtime) {
    if (!runtime) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire)) {
        if (runtime != primary_rt)
            return;
    }
    g_shot_ctrl.OnOverlayTick();
}

void OnReShadeBeginEffects(effect_runtime *runtime, command_list *cmd_list, resource_view rtv, resource_view) {
    if (!g_shot_ctrl.pending_before_fx_shot.load(std::memory_order_acquire))
        return;
    if (!runtime || !IsD3D12Device(runtime->get_device()))
        return;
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

    ScopedAddonDispatch guard;
    if (transition_bb)
        EmitSafeBarrier(cmd_list, cur_bb, resource_usage::render_target, resource_usage::present);
    char post_buf[48] = {};
    runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Before", post_buf, sizeof(post_buf)));
    if (transition_bb)
        EmitSafeBarrier(cmd_list, cur_bb, resource_usage::present, resource_usage::render_target);
}

void OnReShadeFinishEffects(effect_runtime *runtime, command_list *cmd_list, resource_view rtv, resource_view) {
    if (!g_shot_ctrl.pending_after_fx_shot.load(std::memory_order_acquire))
        return;
    if (!runtime || !IsD3D12Device(runtime->get_device()))
        return;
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

    ScopedAddonDispatch guard;
    if (transition_bb)
        EmitSafeBarrier(cmd_list, cur_bb, resource_usage::render_target, resource_usage::present);
    char post_buf[48] = {};
    runtime->save_screenshot(
        g_shot_ctrl.FormatDeferredPostfix(save_before ? "After" : nullptr, post_buf, sizeof(post_buf)));
    if (transition_bb)
        EmitSafeBarrier(cmd_list, cur_bb, resource_usage::present, resource_usage::render_target);
}
#endif

bool OnReShadeOpenOverlay(effect_runtime *runtime, bool open, input_source) {
    RefreshModuleCrossLocks();
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire); !primary_rt || runtime == primary_rt) {
        g_overlay_open.store(open, std::memory_order_release);
        if (!open) {
            g_overlay_text_input_active.store(false, std::memory_order_release);
            fo32_runtime::WakeAsyncIniSaverImmediate();
        }
#if WUWA_INCLUDE_EOTF
        g_shot_ctrl.overlay_open.store(open, std::memory_order_release);
        if (!open)
            g_shot_ctrl.InvalidateHotkeyCache();
#endif
    }
    if (g_sync_renodx_fast.load(std::memory_order_acquire)) {
        UpdateRenoDXSync(true);
        if (!open)
            g_sync_renodx_after_overlay_close.store(true, std::memory_order_release);
    }
    return false;
}

void OnReShadePresent(effect_runtime *runtime) {
    if (!runtime || !IsD3D12Device(runtime->get_device())) return;
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire); primary_rt && runtime != primary_rt)
        return;

    SetOverlayTextTrackerRegistered(g_overlay_open.load(std::memory_order_acquire));

    if (g_sync_renodx_after_overlay_close.exchange(false, std::memory_order_acq_rel) &&
        g_sync_renodx_fast.load(std::memory_order_acquire)) {
        UpdateRenoDXSync(true);
    }

#if WUWA_INCLUDE_EOTF
    if (effect_runtime *primary_rt = g_runtime.load(std::memory_order_acquire); !primary_rt || runtime == primary_rt) {
        const bool overlay_is_open = g_shot_ctrl.overlay_open.load(std::memory_order_acquire);
        if (g_shot_ctrl.pending_before_fx_shot.exchange(false, std::memory_order_acq_rel) && !overlay_is_open) {
            char post_buf[48] = {};
            ScopedAddonDispatch guard;
            runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Before", post_buf, sizeof(post_buf)));
        }

        if (g_shot_ctrl.pending_after_fx_shot.exchange(false, std::memory_order_acq_rel)) {
            const bool save_before = g_shot_ctrl.pending_after_fx_save_before.exchange(false, std::memory_order_acq_rel);
            if (!overlay_is_open) {
                char post_buf[48] = {};
                ScopedAddonDispatch guard;
                runtime->save_screenshot(
                    g_shot_ctrl.FormatDeferredPostfix(save_before ? "After" : nullptr, post_buf, sizeof(post_buf)));
            }
        }

        if (g_shot_ctrl.pending_overlay_shot.exchange(false, std::memory_order_acq_rel)) {
            char post_buf[48] = {};
            ScopedAddonDispatch guard;
            runtime->save_screenshot(g_shot_ctrl.FormatDeferredPostfix("Overlay", post_buf, sizeof(post_buf)));
        }

        g_shot_ctrl.OnReShadePresentEnd(OnSuppressScreenshotOverlay);
    }
#endif

    // Allocation-free preset path change check OUTSIDE g_cfg_mutex so preset flush/reconcile never stalls render threads
    std::string loaded_path_copy;
    {
        std::lock_guard<std::mutex> lock(g_cfg_mutex);
        loaded_path_copy = g_loaded_preset_path;
    }
    if (HasPresetPathChanged(runtime, loaded_path_copy)) {
        LoadSettings(runtime);
        if (g_sync_renodx_fast.load(std::memory_order_acquire))
            UpdateRenoDXSync(true);
    }

    ProcessHotkeys(runtime);
}

// ============================================================================
// Plain-English ImGui Overlay UI
// ============================================================================

void HelpTooltip(const char *text) {
    const char *loc = Tr(text);
    if (loc && loc[0] != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
        ImGui::TextUnformatted(loc);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

float ComputeSliderWidth(const char *label = nullptr) {
    const ImGuiStyle &st = ImGui::GetStyle();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float btn_w = ImGui::GetFrameHeight() + st.ItemSpacing.x;
    float w = (avail - btn_w) * 0.54f;
    if (label && label[0]) {
        const float label_w = ImGui::CalcTextSize(label, nullptr, true).x;
        if (label_w > 0.0f) {
            const float max_for_label = avail - btn_w - st.ItemInnerSpacing.x - label_w - 4.0f;
            if (max_for_label < w)
                w = max_for_label;
        }
    }
    return (std::max)(110.0f, w);
}

bool ResetIconButton(const char *id, bool is_default) {
    const float size = ImGui::GetFrameHeight();
    ImGui::BeginDisabled(is_default);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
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
    return clicked;
}

bool SliderFloatWithReset(const char *label, float &val, float default_val,
                          float min_v, float max_v, const char *fmt, const char *tooltip) {
    bool changed = false;
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###val", disp);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ComputeSliderWidth(disp));
    changed |= ImGui::SliderFloat(wlabel, &val, min_v, max_v, fmt);
    HelpTooltip(tooltip);

    ImGui::SameLine();
    const bool is_default = std::fabs(val - default_val) < 1e-4f;
    if (ResetIconButton("##reset", is_default)) {
        val = default_val;
        changed = true;
    }
    if (ImGui::IsItemHovered()) {
        char val_buf[32] = {};
        std::snprintf(val_buf, sizeof(val_buf), fmt, default_val);
        ImGui::SetTooltip(Tr("Reset to default (%s)"), val_buf);
    }
    ImGui::PopID();
    return changed;
}

bool SliderIntWithReset(const char *label, int &val, int default_val,
                        int min_v, int max_v, const char *tooltip) {
    bool changed = false;
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###val", disp);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ComputeSliderWidth(disp));
    changed |= ImGui::SliderInt(wlabel, &val, min_v, max_v);
    HelpTooltip(tooltip);

    ImGui::SameLine();
    const bool is_default = (val == default_val);
    if (ResetIconButton("##reset", is_default)) {
        val = default_val;
        changed = true;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(Tr("Reset to default (%d)"), default_val);
    ImGui::PopID();
    return changed;
}

bool HotkeyPicker(const char *label, int &vk_code, const char *tooltip, bool &any_active) {
    bool changed = false;
    const char *disp = Tr(label);
    const char *hint = Tr("Click & press key...");
    const char *listen_txt = Tr("Press any key...");
    ImGui::PushID(label);

    const char *key_name = Tr(GetKeyName(vk_code));
    char buf[96] = {};
    if (key_name && key_name[0] != '\0')
        std::snprintf(buf, sizeof(buf), "%s", key_name);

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
        const int pressed = GetLastKeyPressedImGui();
        if (pressed != 0) {
            if (pressed == VK_BACK || pressed == VK_DELETE) {
                if (vk_code != 0) { vk_code = 0; changed = true; }
            } else if (pressed != VK_ESCAPE) {
                if (vk_code != pressed) { vk_code = pressed; changed = true; }
            }
        }
    } else if (enter_deact) {
        any_active = true;
        if (vk_code != VK_RETURN) {
            vk_code = VK_RETURN;
            changed = true;
        }
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(disp);
    HelpTooltip(tooltip);

    if (vk_code != 0) {
        ImGui::SameLine();
        if (ImGui::SmallButton("X")) {
            vk_code = 0;
            changed = true;
        }
        HelpTooltip("Clear this shortcut key.");
    }

    ImGui::PopID();
    return changed;
}

bool CheckboxWithReset(const char *label, bool &val, bool def_val, const char *tooltip) {
    const char *disp = Tr(label);
    char wlabel[256] = {};
    std::snprintf(wlabel, sizeof(wlabel), "%s###chk", disp);
    ImGui::PushID(label);
    bool ch = ImGui::Checkbox(wlabel, &val);
    HelpTooltip(tooltip);
    if (val != def_val) {
        ImGui::SameLine();
        if (ResetIconButton("##chk_reset", false)) {
            val = def_val;
            ch = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(Tr("Reset to default (%s)"), Tr(def_val ? "Checked" : "Unchecked"));
    }
    ImGui::PopID();
    return ch;
}

bool ComboWithReset(const char *label, int &val, int def_val,
                    const char *const items[], int count, const char *tooltip) {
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

    ImGui::SameLine();
    const bool is_default = (val == def_val);
    if (ResetIconButton("##reset", is_default)) {
        val = def_val;
        ch = true;
    }
    if (ImGui::IsItemHovered() && def_val >= 0 && def_val < safe_count)
        ImGui::SetTooltip(Tr("Reset to default (%s)"), loc_items[def_val]);
    ImGui::PopID();
    return ch;
}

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
        HelpTooltip("Right-click section header or click here to restore this section to defaults.");
    }
    ImGui::PopID();
    return open;
}

bool IsNativeGlareSectionModified(const AddonSettings &c, bool renodx_loaded) {
    return c.native_ue4_glare_step != kDefaults.native_ue4_glare_step ||
           (!renodx_loaded && std::fabs(c.native_bloom_intensity - kDefaults.native_bloom_intensity) > 1e-2f);
}

void ResetNativeGlareSection(AddonSettings &c) {
    c.native_ue4_glare_step = kDefaults.native_ue4_glare_step;
    c.native_bloom_intensity = kDefaults.native_bloom_intensity;
}

bool IsExtraGlowSectionModified(const AddonSettings &c) {
    // Preserves hotkey_bloom intentionally
    return c.enable_bloom != kDefaults.enable_bloom ||
           std::fabs(c.bloom_intensity - kDefaults.bloom_intensity) > 1e-4f ||
           std::fabs(c.bloom_saturation - kDefaults.bloom_saturation) > 1e-4f ||
           std::fabs(c.glare_blend - kDefaults.glare_blend) > 1e-4f ||
           std::fabs(c.glare_scatter_radius - kDefaults.glare_scatter_radius) > 1e-4f ||
           std::fabs(c.vfx_emissive_bleed - kDefaults.vfx_emissive_bleed) > 1e-4f;
}

void ResetExtraGlowSection(AddonSettings &c) {
    c.enable_bloom         = kDefaults.enable_bloom;
    c.bloom_intensity      = kDefaults.bloom_intensity;
    c.bloom_saturation     = kDefaults.bloom_saturation;
    c.glare_blend          = kDefaults.glare_blend;
    c.glare_scatter_radius = kDefaults.glare_scatter_radius;
    c.vfx_emissive_bleed   = kDefaults.vfx_emissive_bleed;
}

bool IsAdvancedGlowSectionModified(const AddonSettings &c) {
    return c.strict_3d_only != kDefaults.strict_3d_only ||
           c.auto_scale_from_paper_white != kDefaults.auto_scale_from_paper_white ||
           std::fabs(c.bloom_threshold_nits - kDefaults.bloom_threshold_nits) > 1e-2f ||
           std::fabs(c.soft_knee - kDefaults.soft_knee) > 1e-4f ||
           std::fabs(c.ocular_psf_curve - kDefaults.ocular_psf_curve) > 1e-4f ||
           std::fabs(c.firefly_suppression - kDefaults.firefly_suppression) > 1e-4f ||
           std::fabs(c.peak_shoulder_start - kDefaults.peak_shoulder_start) > 1e-4f;
}

void ResetAdvancedGlowSection(AddonSettings &c) {
    c.strict_3d_only              = kDefaults.strict_3d_only;
    c.auto_scale_from_paper_white = kDefaults.auto_scale_from_paper_white;
    c.bloom_threshold_nits        = kDefaults.bloom_threshold_nits;
    c.soft_knee                   = kDefaults.soft_knee;
    c.ocular_psf_curve            = kDefaults.ocular_psf_curve;
    c.firefly_suppression         = kDefaults.firefly_suppression;
    c.peak_shoulder_start         = kDefaults.peak_shoulder_start;
}

bool IsDisplayBrightnessSectionModified(const AddonSettings &c
#if WUWA_INCLUDE_EOTF
    , const EotfConfig &ec
#endif
) {
    return c.sync_renodx != kDefaults.sync_renodx ||
           c.preset_mode != kDefaults.preset_mode ||
#if WUWA_INCLUDE_EOTF
           std::fabs(ec.boost_roll_off - kEotfDefaults.boost_roll_off) > 1e-2f ||
#else
           std::fabs(c.peak_nits - kDefaults.peak_nits) > 1e-2f ||
#endif
           std::fabs(c.paper_white_nits - kDefaults.paper_white_nits) > 1e-2f ||
           std::fabs(c.ui_nits - kDefaults.ui_nits) > 1e-2f ||
           c.pre_ui_gamma != kDefaults.pre_ui_gamma;
}

void ResetDisplayBrightnessSection(AddonSettings &c
#if WUWA_INCLUDE_EOTF
    , EotfConfig &ec
#endif
) {
    c.sync_renodx      = kDefaults.sync_renodx;
    c.preset_mode      = kDefaults.preset_mode;
    c.peak_nits        = kDefaults.peak_nits;
#if WUWA_INCLUDE_EOTF
    ec.boost_roll_off  = kEotfDefaults.boost_roll_off;
#endif
    c.paper_white_nits = kDefaults.paper_white_nits;
    c.ui_nits          = kDefaults.ui_nits;
    c.pre_ui_gamma     = kDefaults.pre_ui_gamma;
}

#if WUWA_INCLUDE_EOTF
bool IsEotfMainSectionModified(const EotfConfig &c) {
    return c.enable_eotf_boost != kEotfDefaults.enable_eotf_boost ||
           c.boost_mode != kEotfDefaults.boost_mode ||
           c.hook_timing != kEotfDefaults.hook_timing ||
           c.exclude_from_screenshots != kEotfDefaults.exclude_from_screenshots ||
           std::fabs(c.max_apl_boost_strength - kEotfDefaults.max_apl_boost_strength) > 1e-4f ||
           std::fabs(c.highlight_contrast_strength - kEotfDefaults.highlight_contrast_strength) > 1e-2f ||
           c.enable_shadow_protection != kEotfDefaults.enable_shadow_protection ||
           std::fabs(c.shadow_protect_nits - kEotfDefaults.shadow_protect_nits) > 1e-4f ||
           c.enable_near_black_lift != kEotfDefaults.enable_near_black_lift ||
           std::fabs(c.near_black_lift_nits - kEotfDefaults.near_black_lift_nits) > 1e-4f ||
           c.enable_color_preserve != kEotfDefaults.enable_color_preserve ||
           std::fabs(c.color_preserving_boost_pct - kEotfDefaults.color_preserving_boost_pct) > 1e-2f;
}

void ResetEotfMainSection(EotfConfig &c) {
    c.enable_eotf_boost           = kEotfDefaults.enable_eotf_boost;
    c.boost_mode                  = kEotfDefaults.boost_mode;
    c.hook_timing                 = kEotfDefaults.hook_timing;
    c.exclude_from_screenshots    = kEotfDefaults.exclude_from_screenshots;
    c.max_apl_boost_strength      = kEotfDefaults.max_apl_boost_strength;
    c.highlight_contrast_strength = kEotfDefaults.highlight_contrast_strength;
    c.enable_shadow_protection    = kEotfDefaults.enable_shadow_protection;
    c.shadow_protect_nits         = kEotfDefaults.shadow_protect_nits;
    c.enable_near_black_lift      = kEotfDefaults.enable_near_black_lift;
    c.near_black_lift_nits        = kEotfDefaults.near_black_lift_nits;
    c.enable_color_preserve       = kEotfDefaults.enable_color_preserve;
    c.color_preserving_boost_pct  = kEotfDefaults.color_preserving_boost_pct;
}

bool IsPerAplSectionModified(const EotfConfig &c)        { return fo32_runtime::IsEotfPerAplModified(c); }
void ResetPerAplSection(EotfConfig &c)                   { fo32_runtime::ResetEotfPerApl(c); }
bool IsSharpenSectionModified(const EotfConfig &c)       { return fo32_runtime::IsEotfSharpenModified(c); }
void ResetSharpenSection(EotfConfig &c)                  { fo32_runtime::ResetEotfSharpen(c); }
bool IsToolsSectionModified(const EotfConfig &c)         { return fo32_runtime::IsEotfToolsModified(c); }
void ResetToolsSection(EotfConfig &c)                    { fo32_runtime::ResetEotfTools(c); }
bool IsAdvancedBoostSectionModified(const EotfConfig &c) {
    return fo32_runtime::IsEotfAdvModified(c) || c.hdr_input_mode != kEotfDefaults.hdr_input_mode;
}
void ResetAdvancedBoostSection(EotfConfig &c) {
    fo32_runtime::ResetEotfAdv(c);
    c.hdr_input_mode = kEotfDefaults.hdr_input_mode;
}
#endif // WUWA_INCLUDE_EOTF

void DrawSettingsOverlay(effect_runtime *runtime) {
    RefreshModuleCrossLocks();
    fo32_i18n::DrawLanguageSwitchRow();
    ImGui::Separator();

    if (runtime && !IsD3D12Device(runtime->get_device())) {
        ImGui::TextUnformatted(Tr("WuWa Ocular Glare Bloom: Inactive (Requires DirectX 12)."));
        return;
    }

#if !WUWA_INCLUDE_EOTF
    if (YieldedToUnified()) {
        ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
            "%s", Tr("Paused: WuWa_GlareBloom_EOTF.addon64 is loaded and handling Eye-Glare + HDR Boost."));
        return;
    }
#endif

    std::string gpu_status_copy;
#if WUWA_INCLUDE_EOTF
    std::string eotf_status_note_copy;
#endif
    {
        std::lock_guard<std::mutex> glock(g_gpu_mutex);
        gpu_status_copy = g_gpu.status_msg;
#if WUWA_INCLUDE_EOTF
        eotf_status_note_copy = g_gpu.status_note;
#endif
    }

    AddonSettings cfg{};
#if WUWA_INCLUDE_EOTF
    EotfConfig eotf_cfg{};
#endif
    bool found_renodx = false;
    bool renodx_has_peak = false;
    bool renodx_has_pw = false;
    bool renodx_has_ui = false;
    bool renodx_has_gamma = false;
    bool renodx_has_bloom = false;
    float renodx_peak = fo32_runtime::kMonitorDefaultRollOffNits;
    float renodx_pw = 203.0f;
    float renodx_ui = 203.0f;
    int renodx_gamma = 1;
    float renodx_bloom = 100.0f;
    char active_sec[64] = {};
    {
        std::lock_guard<std::mutex> clock(g_cfg_mutex);
        if (g_cfg.sync_renodx)
            UpdateRenoDXSyncLocked(false);
        cfg = g_cfg;
#if WUWA_INCLUDE_EOTF
        eotf_cfg = g_eotf_cfg;
#endif
        found_renodx     = g_found_renodx_keys;
        renodx_has_peak  = g_renodx_has_peak;
        renodx_has_pw    = g_renodx_has_paper_white;
        renodx_has_ui    = g_renodx_has_ui_nits;
        renodx_has_gamma = g_renodx_has_gamma;
        renodx_has_bloom = g_renodx_has_bloom;
        renodx_peak      = g_renodx_peak_nits;
        renodx_pw        = g_renodx_paper_white_nits;
        renodx_ui        = g_renodx_ui_nits;
        renodx_gamma     = g_renodx_preui_gamma;
        renodx_bloom     = g_renodx_bloom_pct;
        std::snprintf(active_sec, sizeof(active_sec), "%s", g_active_section);
    }

    bool changed = false;
    bool need_force_renodx_sync = false;
    bool any_hotkey_active = false;

    const auto eff_peak_fn = [&]() -> float {
        if (cfg.sync_renodx && renodx_has_peak) return renodx_peak;
#if WUWA_INCLUDE_EOTF
        return std::clamp(eotf_cfg.boost_roll_off, 200.0f, fo32_runtime::kMonitorMaxNits);
#else
        return cfg.peak_nits;
#endif
    };
    const auto eff_pw_fn = [&]() -> float {
        return (cfg.sync_renodx && renodx_has_pw) ? renodx_pw : cfg.paper_white_nits;
    };
    const auto eff_ui_fn = [&]() -> float {
        return (cfg.sync_renodx && renodx_has_ui) ? renodx_ui : cfg.ui_nits;
    };

    const bool nb_used = g_native_bloom_used_display.load(std::memory_order_relaxed);
    const bool has_bb = (g_gpu.bb_width.load(std::memory_order_acquire) > 0 &&
                         g_gpu.bb_height.load(std::memory_order_acquire) > 0);
    const bool display_is_sdr = has_bb && !g_gpu.bb_is_hdr.load(std::memory_order_acquire);
    const float eff_peak = display_is_sdr ? cfg.paper_white_nits : eff_peak_fn();
    const float eff_pw = display_is_sdr ? cfg.paper_white_nits : eff_pw_fn();
    const float eff_ui = display_is_sdr ? cfg.paper_white_nits : eff_ui_fn();
    const float eff_thresh = cfg.auto_scale_from_paper_white
        ? (std::max)(eff_pw * 0.85f, 1.0f)
        : (std::max)(cfg.bloom_threshold_nits, 1.0f);

    // Plain-English / Localized top status lines
#if WUWA_INCLUDE_EOTF
    if (EotfPausedForStandalone()) {
        ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
            "%s", Tr("HDR Brightness Boost Paused: standalone FO32U2P_EOTF_PreFG.addon64 is also loaded."));
    } else if (!ComputeEotfNeed(eotf_cfg)) {
        ImGui::TextUnformatted(Tr("FO32U2P Boost Status: Off"));
    } else if (has_bb && !EotfDisplaySupportsHdr()) {
        ImGui::TextColored(ImVec4(0.85f, 0.55f, 0.35f, 1.0f),
            "%s", Tr("FO32U2P Boost Status: Inactive (SDR Display - HDR Only)"));
    } else if (eotf_cfg.hook_timing == 2) {
        if (g_gpu.running_preui_eotf.load(std::memory_order_acquire)) {
            ImGui::TextColored(ImVec4(0.30f, 1.00f, 0.35f, 1.0f),
                "%s", Tr("FO32U2P Boost Status: Running Before HUD (3D World Only)"));
        } else {
            ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
                "%s", Tr("FO32U2P Boost Status: Standby (Before HUD - 2D Menu / Waiting for 3D)"));
        }
    } else {
        const bool prefg = g_gpu.running_prefg.load(std::memory_order_acquire) && (eotf_cfg.hook_timing == 0);
        if (prefg) {
            ImGui::TextColored(ImVec4(0.30f, 1.00f, 0.35f, 1.0f),
                "%s", Tr("FO32U2P Boost Status: Running Before Frame Generation (1x per Native Frame)"));
        } else {
            ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
                "%s", Tr("FO32U2P Boost Status: Running After Frame Generation (Standard)"));
        }
    }
    if (!eotf_status_note_copy.empty()) {
        ImGui::TextColored(ImVec4(1.00f, 0.85f, 0.25f, 1.0f),
            "%s", Tr(eotf_status_note_copy.c_str()));
    }
#endif

    const bool renodx_loaded = g_renodx_module_loaded.load(std::memory_order_acquire);
    const bool blend_scale_unsupported = (g_native_bloom_blend_scale_state.load(std::memory_order_acquire) < 0);
    const bool manual_bloom_scaled = !renodx_loaded && !blend_scale_unsupported && std::fabs(cfg.native_bloom_intensity - 100.0f) > 0.5f;

    if (cfg.native_ue4_glare_step == 0) {
        if (manual_bloom_scaled) {
            ImGui::Text(Tr("Eye-Glare Patch: Off (Original Game Bloom, %.0f%% Intensity)"),
                        cfg.native_bloom_intensity);
        } else {
            ImGui::TextUnformatted(Tr("Eye-Glare Patch: Off (Using Original Game Bloom)"));
        }
    } else if (manual_bloom_scaled) {
        ImGui::Text(Tr("Eye-Glare Patch: %s (%d%% Strength, %.0f%% Intensity)"),
                    Tr(nb_used ? "Active" : "Ready (Waiting for Bright Scene)"),
                    cfg.native_ue4_glare_step * 25,
                    cfg.native_bloom_intensity);
    } else {
        ImGui::Text(Tr("Eye-Glare Patch: %s (%d%% Strength)"),
                    Tr(nb_used ? "Active" : "Ready (Waiting for Bright Scene)"),
                    cfg.native_ue4_glare_step * 25);
    }

    if (display_is_sdr) {
        if (ComputeBloomActive(cfg)) {
            ImGui::Text(Tr("Extra HDR Glow: %s  |  Display: SDR (Auto)"),
                        Tr(gpu_status_copy.c_str()));
        } else {
            ImGui::TextUnformatted(Tr("Extra HDR Glow: Off  |  Display: SDR (Auto)"));
        }
    } else if (ComputeBloomActive(cfg)) {
        ImGui::Text(Tr("Extra HDR Glow: %s  |  RenoDX Sync: %s"),
                    Tr(gpu_status_copy.c_str()),
                    Tr((cfg.sync_renodx && found_renodx) ? "On" : "Manual"));
    } else {
        ImGui::Text(Tr("Extra HDR Glow: Off  |  RenoDX Sync: %s"),
                    Tr((cfg.sync_renodx && found_renodx) ? "On" : "Manual"));
    }

    ImGui::Separator();

    // ---- Section 1: Display Brightness & RenoDX Sync (Open by default) ----
    bool reset_disp = false;
    const bool disp_mod = IsDisplayBrightnessSectionModified(cfg
#if WUWA_INCLUDE_EOTF
        , eotf_cfg
#endif
    );
    if (BeginSectionWithReset("1. Display Brightness & RenoDX Sync", true, disp_mod, reset_disp)) {
        if (display_is_sdr) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.85f, 1.00f, 1.0f));
            ImGui::TextWrapped("%s",
                Tr("Display Mode: Standard Display (SDR) - GlareBloom adapts automatically; HDR brightness settings are inactive in SDR."));
            ImGui::PopStyleColor();
        }
        const bool prev_sync = cfg.sync_renodx;
        if (CheckboxWithReset("Sync Brightness Levels from RenoDX", cfg.sync_renodx, kDefaults.sync_renodx,
                "Reads Peak Brightness, Game Brightness, Pre-UI calibration scale, and Bloom Intensity from RenoDX.\n"
                "Unchecking copies your last synced brightness values into the manual sliders below and stops background polling completely.")) {
            changed = true;
            if (prev_sync && !cfg.sync_renodx) {
                if (renodx_has_peak) {
                    cfg.peak_nits = std::clamp(renodx_peak, 200.0f, fo32_runtime::kMonitorMaxNits);
#if WUWA_INCLUDE_EOTF
                    eotf_cfg.boost_roll_off = std::clamp(renodx_peak, 0.0f, fo32_runtime::kMonitorMaxNits);
#endif
                }
                if (renodx_has_pw)
                    cfg.paper_white_nits = std::clamp(renodx_pw, 80.0f, 1000.0f);
                if (renodx_has_ui)
                    cfg.ui_nits = std::clamp(renodx_ui, 48.0f, 1000.0f);
                if (renodx_has_gamma)
                    cfg.pre_ui_gamma = std::clamp(renodx_gamma, 0, 2);
            } else if (!prev_sync && cfg.sync_renodx) {
                need_force_renodx_sync = true;
            }
        }

        if (cfg.sync_renodx) {
            static const char *kPresetLabels[] = {
                "Auto (Follow Last Changed Preset)",
                "Preset #1",
                "Preset #2",
                "Preset #3"
            };
            if (ComboWithReset("RenoDX Preset Source", cfg.preset_mode, kDefaults.preset_mode,
                               kPresetLabels, 4,
                               "RenoDX does not save an active preset index to disk. Auto follows whichever preset you edited most recently; pick Preset #1, #2, or #3 to lock to one slot.")) {
                changed = true;
                need_force_renodx_sync = true;
            }
            if (!display_is_sdr) {
                ImGui::Text(Tr("Active Brightness: Peak %.0f (%s)  |  Game %.0f (%s)  |  Pre-UI Scale %.0f nits"),
                            eff_peak_fn(), Tr(renodx_has_peak ? "RenoDX" : "Manual"),
                            eff_pw_fn(), Tr(renodx_has_pw ? "RenoDX" : "Manual"),
                            eff_ui_fn());
            }
        }

        if (!(cfg.sync_renodx && renodx_has_peak)) {
#if WUWA_INCLUDE_EOTF
            changed |= SliderFloatWithReset("Peak Brightness Limit (Nits)", eotf_cfg.boost_roll_off,
                kEotfDefaults.boost_roll_off, 0.0f, fo32_runtime::kMonitorMaxNits, "%.0f",
                "Shared display peak limit (in nits) for both HDR Brightness Boost roll-off and Extra HDR Glow highlight protection (1000 default).");
#else
            changed |= SliderFloatWithReset("Peak Brightness Limit (Nits)", cfg.peak_nits,
                kDefaults.peak_nits, 200.0f, fo32_runtime::kMonitorMaxNits, "%.0f",
                "Manual display peak brightness limit in nits (1000 default).");
#endif
        }
        if (!(cfg.sync_renodx && renodx_has_pw)) {
            changed |= SliderFloatWithReset("Game Brightness / Paper White (Nits)", cfg.paper_white_nits,
                kDefaults.paper_white_nits, 80.0f, 1000.0f, "%.0f",
                "Manual diffuse game brightness in nits (203 default).");
        }
        if (!(cfg.sync_renodx && renodx_has_ui)) {
            changed |= SliderFloatWithReset("Pre-UI Calibration Scale (Nits)", cfg.ui_nits,
                kDefaults.ui_nits, 48.0f, 1000.0f, "%.0f",
                "Calibration value only (does NOT adjust HUD brightness).\n"
                "Matches your HDR UI white level so Before HUD 3D Boost and Pre-UI Glow decode to accurate nits when RenoDX sync is off (203 nits default).");
        }
        if (!(cfg.sync_renodx && renodx_has_gamma)) {
            static const char *kPreUiGammaLabels[] = {
                "sRGB",
                "Gamma 2.2",
                "Gamma 2.4"
            };
            changed |= ComboWithReset("Pre-UI Gamma Curve", cfg.pre_ui_gamma, kDefaults.pre_ui_gamma,
                kPreUiGammaLabels, 3,
                "Gamma transfer curve used when decoding WuWa's Pre-UI FP16 buffer while RenoDX Sync is turned off (match RenoDX SwapChainGammaCorrection).");
        }
    }
    if (reset_disp) {
        ResetDisplayBrightnessSection(cfg
#if WUWA_INCLUDE_EOTF
            , eotf_cfg
#endif
        );
        if (cfg.sync_renodx)
            need_force_renodx_sync = true;
        changed = true;
    }

#if WUWA_INCLUDE_EOTF
    // ---- Section 2: FO32U2P HDR Brightness Boost (Open by default) ----
    bool reset_eotf_main = false;
    if (BeginSectionWithReset("2. FO32U2P HDR Brightness Boost", true,
                              !EotfPausedForStandalone() && IsEotfMainSectionModified(eotf_cfg), reset_eotf_main)) {
        if (EotfPausedForStandalone()) {
            ImGui::TextWrapped("%s", Tr("Remove FO32U2P_EOTF_PreFG.addon64 from the game folder if you want this unified add-on to control HDR Brightness Boost."));
        } else {
            changed |= CheckboxWithReset("Enable HDR Brightness Boost", eotf_cfg.enable_eotf_boost, kEotfDefaults.enable_eotf_boost,
                "Compensates for the FO32U2P (F06) monitor dimming curve in medium and bright HDR scenes.");

            changed |= HotkeyPicker("Toggle Brightness Boost Hotkey", eotf_cfg.hotkey_eotf,
                "Click this box and press any key to toggle HDR Brightness Boost in-game (Backspace/Delete clears).",
                any_hotkey_active);

            static const char *kBoostModes[] = {
                "Fast - Best FPS (Skips Highlight Contrast)",
                "Full - Extra Highlight Contrast"
            };
            changed |= ComboWithReset("Boost Quality Mode", eotf_cfg.boost_mode, kEotfDefaults.boost_mode,
                                      kBoostModes, 2,
                                      "Full preserves extra local detail inside bright clouds, fire, and reflections. Fast skips those passes for maximum frame rate.");

            static const char *kTimingModes[] = {
                "Automatic (Before Frame Gen)",
                "Before HUD (3D World Only - Fastest)",
                "Force Standard (After Frame Gen)"
            };
            // Preserve saved INI values (0=Automatic, 1=Force Standard, 2=Before HUD) while ordering
            // the menu as Automatic (default), Before HUD (fastest), Force Standard (slowest fallback).
            int timing_ui_idx = (eotf_cfg.hook_timing == 2) ? 1 : ((eotf_cfg.hook_timing == 1) ? 2 : 0);
            const int def_timing_ui_idx = (kEotfDefaults.hook_timing == 2) ? 1 : ((kEotfDefaults.hook_timing == 1) ? 2 : 0);
            if (ComboWithReset("Hook Timing", timing_ui_idx, def_timing_ui_idx,
                               kTimingModes, 3,
                               "Performance order (fastest to slowest):\n"
                               "1. Before HUD (3D World Only) - Fastest (1 pass per native frame). Boosts the 3D world while keeping the gameplay HUD unboosted (gives 3D more panel ABL headroom with full ABL awareness), and automatically boosts full-screen 2D menus and pre-rendered videos.\n"
                               "2. Automatic (Before Frame Gen) - Default. Boosts 3D + HUD + menus once per native frame before DLSS Frame Gen (2 in-place passes; much faster than After Frame Gen at 3x/4x FG, with automatic Standard fallback when FG is off).\n"
                               "3. Force Standard (After Frame Gen) - Slowest fallback. Runs after Frame Gen on every displayed frame (3-4 passes per native frame at 3x/4x FG).")) {
                eotf_cfg.hook_timing = (timing_ui_idx == 1) ? 2 : ((timing_ui_idx == 2) ? 1 : 0);
                changed = true;
            }

            changed |= CheckboxWithReset("Hide Boost in ReShade Screenshots", eotf_cfg.exclude_from_screenshots, kEotfDefaults.exclude_from_screenshots,
                "Keeps RenoDX and eye-glare in your ReShade screenshots while leaving out monitor brightness boost so Before/After shots look natural on other displays.");

            changed |= SliderFloatWithReset("Overall Boost Strength (Master)", eotf_cfg.max_apl_boost_strength,
                kEotfDefaults.max_apl_boost_strength, 0.0f, 2.0f, "%.2f",
                "Overall brightness boost multiplier (1.00 = recommended FO32U2P F06 calibration).");

            if (eotf_cfg.boost_mode != 0) {
                changed |= SliderFloatWithReset("Highlight Contrast Strength (%)", eotf_cfg.highlight_contrast_strength,
                    kEotfDefaults.highlight_contrast_strength, 0.0f, 150.0f, "%.0f",
                    "Controls how much fine detail is brought back inside bright highlights when Boost Quality Mode is Full.");
            }

            changed |= CheckboxWithReset("Protect Deep Shadows", eotf_cfg.enable_shadow_protection, kEotfDefaults.enable_shadow_protection,
                "Leaves near-black details untouched so pure black stays at 0.000 nits on QD-OLED.");

            if (eotf_cfg.enable_shadow_protection) {
                changed |= SliderFloatWithReset("Shadow Protection Cutoff (Nits)", eotf_cfg.shadow_protect_nits,
                    kEotfDefaults.shadow_protect_nits, 0.0f, 15.0f, "%.2f",
                    "Shadows darker than this level skip brightness boosting and smoothly blend into boost above it.");
            }

            changed |= CheckboxWithReset("Lift Very Dark Shadows", eotf_cfg.enable_near_black_lift, kEotfDefaults.enable_near_black_lift,
                "Gently raises barely-visible shadow detail just above pure black without raising 0.000-nit black.");

            if (eotf_cfg.enable_near_black_lift) {
                changed |= SliderFloatWithReset("Dark Shadow Lift Amount", eotf_cfg.near_black_lift_nits,
                    kEotfDefaults.near_black_lift_nits, 0.0f, 5.0f, "%.2f",
                    "How much gentle lift to add to faint shadows just above pure black.");
            }

            changed |= CheckboxWithReset("Protect Rich Colors in Highlights", eotf_cfg.enable_color_preserve, kEotfDefaults.enable_color_preserve,
                "Holds back boost on deeply saturated bright colors so reds, oranges, and blues do not wash out.");

            if (eotf_cfg.enable_color_preserve) {
                changed |= SliderFloatWithReset("Highlight Color Protection Strength (%)", eotf_cfg.color_preserving_boost_pct,
                    kEotfDefaults.color_preserving_boost_pct, 0.0f, 100.0f, "%.0f",
                    "How strongly vivid highlight colors are protected from washing out (100% = full protection).");
            }

            bool reset_per_apl = false;
            if (BeginSectionWithReset("Per-Brightness-Level Fine Tuning", false, IsPerAplSectionModified(eotf_cfg), reset_per_apl)) {
                changed |= CheckboxWithReset("Use Per-Level Brightness Curve", eotf_cfg.enable_per_apl_boost_strength, kEotfDefaults.enable_per_apl_boost_strength,
                    "Uses custom boost multipliers tuned for each overall scene brightness level.");
                changed |= SliderFloatWithReset("Boost at 3% Brightness",   eotf_cfg.per_apl_03,  kEotfDefaults.per_apl_03,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 3% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 5% Brightness",   eotf_cfg.per_apl_05,  kEotfDefaults.per_apl_05,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 5% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 7% Brightness",   eotf_cfg.per_apl_07,  kEotfDefaults.per_apl_07,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 7% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 10% Brightness",  eotf_cfg.per_apl_10,  kEotfDefaults.per_apl_10,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 10% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 14% Brightness",  eotf_cfg.per_apl_14,  kEotfDefaults.per_apl_14,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 14% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 18% Brightness",  eotf_cfg.per_apl_18,  kEotfDefaults.per_apl_18,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 18% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 22% Brightness",  eotf_cfg.per_apl_22,  kEotfDefaults.per_apl_22,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 22% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 25% Brightness",  eotf_cfg.per_apl_25,  kEotfDefaults.per_apl_25,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 25% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 35% Brightness",  eotf_cfg.per_apl_35,  kEotfDefaults.per_apl_35,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 35% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 50% Brightness",  eotf_cfg.per_apl_50,  kEotfDefaults.per_apl_50,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 50% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 75% Brightness",  eotf_cfg.per_apl_75,  kEotfDefaults.per_apl_75,  0.0f, 2.0f, "%.2f", "Boost multiplier when about 75% of the screen is bright.");
                changed |= SliderFloatWithReset("Boost at 100% Brightness", eotf_cfg.per_apl_100, kEotfDefaults.per_apl_100, 0.0f, 2.0f, "%.2f", "Boost multiplier when the screen is bright full-field.");
            }
            if (reset_per_apl) {
                ResetPerAplSection(eotf_cfg);
                changed = true;
            }

            bool reset_sharpen = false;
            if (BeginSectionWithReset("Optional HDR Sharpening", false, IsSharpenSectionModified(eotf_cfg), reset_sharpen)) {
                changed |= CheckboxWithReset("Enable HDR Image Sharpening", eotf_cfg.enable_neural_sharpen, kEotfDefaults.enable_neural_sharpen,
                    "Adds subtle HDR texture crispness before brightness boosting.");
                if (eotf_cfg.enable_neural_sharpen) {
                    changed |= SliderFloatWithReset("Stationary Sharpening Amount", eotf_cfg.neural_sharpen_intensity,
                        kEotfDefaults.neural_sharpen_intensity, 0.0f, 2.0f, "%.2f",
                        "Sharpening strength when the camera is still.");
                    changed |= SliderFloatWithReset("Extra Sharpening During Camera Pans", eotf_cfg.neural_sharpen_motion_boost,
                        kEotfDefaults.neural_sharpen_motion_boost, 0.0f, 2.0f, "%.2f",
                        "Adds extra crispness during fast camera movement at a steady real-time rate across all framerates.");
                }
            }
            if (reset_sharpen) {
                ResetSharpenSection(eotf_cfg);
                changed = true;
            }

            bool reset_tools = false;
            if (BeginSectionWithReset("Compare & Stats Tools", false, IsToolsSectionModified(eotf_cfg), reset_tools)) {
                changed |= CheckboxWithReset("Split-Screen Before / After", eotf_cfg.enable_split_screen_compare, kEotfDefaults.enable_split_screen_compare,
                    "Shows the unboosted image on the left and the boosted image on the right.");
                if (eotf_cfg.enable_split_screen_compare) {
                    changed |= SliderFloatWithReset("Split-Screen Divider Position", eotf_cfg.split_screen_position,
                        kEotfDefaults.split_screen_position, 0.0f, 1.0f, "%.2f",
                        "Moves the vertical Before / After line across the screen.");
                }
                changed |= CheckboxWithReset("Show On-Screen Brightness Stats", eotf_cfg.show_osd, kEotfDefaults.show_osd,
                    "Displays live scene brightness, boosted brightness, peak nits, and HDR signal mode.");
                if (eotf_cfg.show_osd) {
                    changed |= SliderFloatWithReset("Stats Text Brightness", eotf_cfg.osd_brightness,
                        kEotfDefaults.osd_brightness, 0.05f, 1.0f, "%.2f",
                        "Adjusts how bright the on-screen stats text appears.");
                }
            }
            if (reset_tools) {
                ResetToolsSection(eotf_cfg);
                changed = true;
            }

            bool reset_adv_boost = false;
            if (BeginSectionWithReset("Advanced Boost Settings", false, IsAdvancedBoostSectionModified(eotf_cfg), reset_adv_boost)) {
                {
                    const bool adv_prefg = g_gpu.running_prefg.load(std::memory_order_acquire) && (eotf_cfg.hook_timing == 0);
                    const bool adv_preui = g_gpu.running_preui_eotf.load(std::memory_order_acquire) && (eotf_cfg.hook_timing == 2);
                    const char *stage_label = (eotf_cfg.hook_timing == 2)
                        ? (adv_preui ? "Before HUD 3D" : "Standby (Before HUD)")
                        : (adv_prefg ? "Pre-FG 1x" : "Post-FG");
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
                                        Tr(stage_label),
                                        static_cast<double>(bps),
                                        static_cast<double>(pps),
                                        gpu_buf);
                    if (ImGui::SmallButton(Tr("Log 2s Pre-FG Diagnostics"))) {
                        g_diag_log_until_ms.store(GetEotfSteadyNowMs() + 2000ull, std::memory_order_release);
                        reshade::log::message(reshade::log::level::info,
                            "WuWa_GlareBloom_EOTF: Started 2-second Pre-FG diagnostic capture.");
                        DumpEotfFlightRecorder();
                    }
                    HelpTooltip("Writes 2 seconds of Pre-FG barrier, copy, and ring-lock events to ReShade.log for troubleshooting Frame Generation.");
                }

                static const char *kHdrSignalModes[] = {
                    "Automatic (Recommended)",
                    "HDR10 (PQ)",
                    "Windows Linear HDR (scRGB)"
                };
                changed |= ComboWithReset("HDR Signal Mode", eotf_cfg.hdr_input_mode, kEotfDefaults.hdr_input_mode,
                    kHdrSignalModes, 3,
                    "Automatic detects HDR10 PQ vs. scRGB from the game swapchain. Change only if a preset or mod requires a manual override.");

                changed |= SliderFloatWithReset("Dark Shadow Lift Fade Range (Nits)", eotf_cfg.near_black_lift_range_nits,
                    kEotfDefaults.near_black_lift_range_nits, 0.5f, 50.0f, "%.1f",
                    "Brightness range where Dark Shadow Lift smoothly fades back to normal.");
                changed |= SliderFloatWithReset("Highlight Color Protection Onset", eotf_cfg.color_preserving_boost_knee,
                    kEotfDefaults.color_preserving_boost_knee, 0.50f, 0.98f, "%.2f",
                    "Controls how close to maximum brightness color protection starts holding back boost.");
                changed |= SliderFloatWithReset("Peak Roll-Off Softness", eotf_cfg.boost_roll_off_shape,
                    kEotfDefaults.boost_roll_off_shape, 0.25f, 4.0f, "%.2f",
                    "Controls how early highlights taper toward your Peak Brightness Limit.");
                changed |= SliderFloatWithReset("Brightness Transition Time (Seconds)", eotf_cfg.transition_speed,
                    kEotfDefaults.transition_speed, 0.0f, 2.0f, "%.2f",
                    "Smoothness time in real-world seconds so brightness adapts naturally at any framerate (0 = instant).");
                changed |= SliderFloatWithReset("Bright-to-Dark Speedup Scale", eotf_cfg.transition_fall_scale,
                    kEotfDefaults.transition_fall_scale, 0.1f, 2.0f, "%.2f",
                    "Speeds up fade-out when entering a dark scene.");
                changed |= SliderIntWithReset("Screen Scan Speed (Updates/Sec)", eotf_cfg.apl_measurement_rate,
                    kEotfDefaults.apl_measurement_rate, 30, 360,
                    "Screen bands measured per real-world second regardless of FPS (120 = full refresh every 50 ms).");
                changed |= SliderFloatWithReset("Hold Boost Above Scene Brightness (%)", eotf_cfg.compensation_freeze_apl_pct,
                    kEotfDefaults.compensation_freeze_apl_pct, 0.0f, 95.0f, "%.1f",
                    "Freezes the boost curve above this overall scene brightness percentage (0 = off).");
                changed |= SliderFloatWithReset("Panel Reference White for APL Meter (Nits)", eotf_cfg.apl_reference_white_nits,
                    kEotfDefaults.apl_reference_white_nits, 10.0f, fo32_runtime::kMonitorMaxNits, "%.0f",
                    "Brightness level (in nits) treated as 100% APL by the panel dimming table and saturated-highlight ceiling (1000 default for Peak 1000 OLEDs).");
            }
            if (reset_adv_boost) {
                ResetAdvancedBoostSection(eotf_cfg);
                changed = true;
            }
        }
    }
    if (reset_eotf_main) {
        ResetEotfMainSection(eotf_cfg);
        changed = true;
    }
#endif // WUWA_INCLUDE_EOTF

    // ---- Section 3 (or 2 in Glare-Only): Wuthering Waves Eye-Glare & Extra Glow ----
    bool reset_glare_sec = false;
#if WUWA_INCLUDE_EOTF
    const char *glare_sec_title = "3. Wuthering Waves Eye-Glare & Extra Glow";
#else
    const char *glare_sec_title = "2. Wuthering Waves Eye-Glare & Extra Glow";
#endif
    if (BeginSectionWithReset(glare_sec_title, true, IsNativeGlareSectionModified(cfg, renodx_loaded), reset_glare_sec)) {
        static const char *kNativeGlareLabels[] = {
            "Off (Original Game Bloom)",
            "25% Eye-Glare",
            "50% Eye-Glare",
            "75% Eye-Glare",
            "100% Eye-Glare (Recommended)"
        };
        changed |= ComboWithReset("Eye-Glare Strength", cfg.native_ue4_glare_step, kDefaults.native_ue4_glare_step,
                                  kNativeGlareLabels, 5,
                                  "Upgrades the game's built-in bloom to a smoother, more natural eye-glare halo in-place with no extra render passes.\n"
                                  "Use the game's or HDR mod's Bloom slider to adjust overall intensity.");

        if (renodx_loaded) {
            if (cfg.sync_renodx) {
                ImGui::Text(Tr("Bloom Intensity: %.0f%% (%s)"),
                            renodx_has_bloom ? renodx_bloom : 100.0f,
                            Tr(renodx_has_bloom ? "Synced from RenoDX" : "RenoDX Default"));
            } else {
                ImGui::TextDisabled("%s", Tr("Bloom Intensity: Managed by RenoDX"));
            }
            HelpTooltip("RenoDX is detected, so this add-on's Bloom Intensity slider is hidden to avoid scaling bloom twice.\n"
                        "Adjust bloom intensity directly in RenoDX (Post-Processing -> Bloom).");
        } else {
            if (blend_scale_unsupported) ImGui::BeginDisabled(true);
            changed |= SliderFloatWithReset("Bloom Intensity (%)", cfg.native_bloom_intensity,
                kDefaults.native_bloom_intensity, 0.0f, 200.0f, "%.0f%%",
                "Adjusts the game's built-in bloom intensity directly on the GPU with zero extra render passes (0% = off, 100% = game default, up to 200% stronger). Works in both SDR and HDR.");
            if (blend_scale_unsupported) ImGui::EndDisabled();
        }

        bool reset_extra_glow = false;
        if (BeginSectionWithReset("Extra HDR Glow Overlay (Optional)", cfg.enable_bloom, IsExtraGlowSectionModified(cfg), reset_extra_glow)) {
            changed |= CheckboxWithReset("Enable Extra HDR Glow Overlay", cfg.enable_bloom, kDefaults.enable_bloom,
                "Adds an optional wide HDR glow on top of the game's bloom.\n"
                "Off by default (allocates zero extra GPU memory when unchecked).");
            changed |= HotkeyPicker("Toggle Extra Glow Hotkey", cfg.hotkey_bloom,
                "Click this box and press any key to toggle Extra HDR Glow in-game (Backspace/Delete clears).",
                any_hotkey_active);

            if (cfg.enable_bloom) {
                changed |= SliderFloatWithReset("Extra Glow Strength", cfg.bloom_intensity, kDefaults.bloom_intensity, 0.0f, 1.0f, "%.2f",
                    "Controls how strong the added glow appears around bright lights and glowing effects.");
                changed |= SliderFloatWithReset("Glow Color Richness", cfg.bloom_saturation, kDefaults.bloom_saturation, 0.0f, 2.0f, "%.2f",
                    "Lower values make glow cleaner and whiter; higher values create richer neon color.");
                changed |= SliderFloatWithReset("Tight Halo vs. Wide Glow", cfg.glare_blend, kDefaults.glare_blend, 0.0f, 1.0f, "%.2f",
                    "0.00 keeps glow tight around bright sources; 1.00 spreads a wider atmospheric haze.");
                changed |= SliderFloatWithReset("Glow Spread Width", cfg.glare_scatter_radius, kDefaults.glare_scatter_radius, 0.5f, 3.0f, "%.2f",
                    "Controls how far out the glow halo reaches across the screen.");
                changed |= SliderFloatWithReset("Combat & Neon Color Spill", cfg.vfx_emissive_bleed, kDefaults.vfx_emissive_bleed, 0.0f, 1.0f, "%.2f",
                    "Lets bright combat effects and glowing accents cast soft colored light onto nearby surfaces without raising pure blacks.");

                bool reset_adv_glow = false;
                if (BeginSectionWithReset("Advanced Glow Controls", false, IsAdvancedGlowSectionModified(cfg), reset_adv_glow)) {
                    changed |= CheckboxWithReset("Skip Videos & Cutscenes (3D Scenes Only)", cfg.strict_3d_only, kDefaults.strict_3d_only,
                        "When checked, extra glow runs only during 3D gameplay and skips pre-rendered videos and 2D screens.");

                    changed |= CheckboxWithReset("Match Glow Cutoff to Game Brightness (85%)", cfg.auto_scale_from_paper_white, kDefaults.auto_scale_from_paper_white,
                        "Automatically sets the glow cutoff to 85% of your Game Brightness / Paper White.\n"
                        "Uncheck to use your saved manual cutoff below.");

                    if (cfg.auto_scale_from_paper_white) {
                        ImGui::Text(Tr("Active Glow Cutoff (Auto): %.0f nits"), eff_thresh);
                    } else {
                        changed |= SliderFloatWithReset("Glow Brightness Cutoff (Nits)", cfg.bloom_threshold_nits, kDefaults.bloom_threshold_nits, 50.0f, 2000.0f, "%.0f",
                            "Minimum pixel brightness (in nits) needed before it starts glowing.");
                    }

                    changed |= SliderFloatWithReset("Glow Fade-In Smoothness", cfg.soft_knee, kDefaults.soft_knee, 0.0f, 1.0f, "%.2f",
                        "Softens the transition where bright areas begin to glow so edges stay smooth.");
                    changed |= SliderFloatWithReset("Natural Eye-Glare Falloff", cfg.ocular_psf_curve, kDefaults.ocular_psf_curve, 0.0f, 1.0f, "%.2f",
                        "0.00 = uniform fade; 1.00 = mimics how human eyes naturally scatter bright light.");
                    changed |= SliderFloatWithReset("Ray-Tracing Sparkle Filter", cfg.firefly_suppression, kDefaults.firefly_suppression, 0.0f, 1.0f, "%.2f",
                        "Smooths out single-pixel ray-tracing sparkles so they do not flicker while keeping stars and tiny point lights intact.");
                    changed |= SliderFloatWithReset("Highlight Clipping Protection", cfg.peak_shoulder_start, kDefaults.peak_shoulder_start, 0.70f, 1.00f, "%.2f",
                        "Gently softens added glow near your Peak Brightness so bright highlights keep detail (1.00 turns protection off).");
                }
                if (reset_adv_glow) {
                    ResetAdvancedGlowSection(cfg);
                    changed = true;
                }
            }
        }
        if (reset_extra_glow) {
            ResetExtraGlowSection(cfg);
            changed = true;
        }
    }
    if (reset_glare_sec) {
        ResetNativeGlareSection(cfg);
        changed = true;
    }

    // ---- Compact Diagnostics (Collapsed by default) ----
    {
        char diag_hdr[128] = {};
        std::snprintf(diag_hdr, sizeof(diag_hdr), "%s###diag", Tr("Diagnostics"));
        if (ImGui::CollapsingHeader(diag_hdr, 0)) {
            static const char *const kHookLabels[8] = {
                "Waiting",
                "Before HUD (After Tonemap)",
                "Before HUD (UI Match)",
                "Before HUD (Blend Fallback)",
                "After HUD (Present Fallback)",
                "Skipped (2D Menu)",
                "Before HUD (Pre-UI Ring)",
                "After HUD (Pre-FG 1x)"
            };
            const int hook_id = std::clamp(g_hook_path_id.load(std::memory_order_relaxed), 0, 7);
            ImGui::Text(Tr("Active Brightness: Peak %.0f (%s)  |  Game %.0f (%s)  |  Pre-UI Scale %.0f nits"),
                        eff_peak, Tr((!display_is_sdr && cfg.sync_renodx && renodx_has_peak) ? "RenoDX" : "Manual"),
                        eff_pw,   Tr((!display_is_sdr && cfg.sync_renodx && renodx_has_pw) ? "RenoDX" : "Manual"),
                        eff_ui);
            const char *renodx_src_disp = (!display_is_sdr && cfg.sync_renodx && found_renodx)
                ? active_sec
                : Tr("Manual");
            ImGui::Text(Tr("RenoDX Source: [%s]  |  Glow Timing: %s  |  Bloom Hash: 0x%08X"),
                        renodx_src_disp, Tr(kHookLabels[hook_id]), g_native_bloom_last_hash.load(std::memory_order_relaxed));
        }
    }

    ImGui::Separator();
    if (ImGui::Button(Tr("Reset All Settings to Defaults"))) {
        cfg = kDefaults;
        g_hk_bloom_tracker.Reset();
#if WUWA_INCLUDE_EOTF
        eotf_cfg = kEotfDefaults;
        g_hk_eotf_tracker.Reset();
        RecordEotfFlightEvent("Reset All Settings to Defaults (hotkeys cleared)");
#endif
        if (cfg.sync_renodx)
            need_force_renodx_sync = true;
        changed = true;
    }
    HelpTooltip("Resets all add-on settings to recommended defaults and clears your keyboard hotkeys.");

    if (any_hotkey_active) {
        g_hotkey_active_until_ms.store(
            fo32_runtime::HotkeyEdgeTracker::SteadyNowMs() + 250,
            std::memory_order_release);
    }

    if (changed) {
        const bool coalesce_drag = ImGui::IsAnyItemActive();
        PendingSettingsSave save_job{};
#if WUWA_INCLUDE_EOTF
        bool log_ui_change = false;
        bool prev_bloom_en = false, next_bloom_en = false;
        bool prev_eotf_en = false, next_eotf_en = false;
        int  prev_timing_val = 0, next_timing_val = 0;
#endif
        {
            std::lock_guard<std::mutex> clock(g_cfg_mutex);
            const AddonSettings prev_glare_cfg = g_cfg;
#if WUWA_INCLUDE_EOTF
            const EotfConfig prev_eotf_cfg = g_eotf_cfg;
            prev_bloom_en   = prev_glare_cfg.enable_bloom;
            next_bloom_en   = cfg.enable_bloom;
            prev_eotf_en    = prev_eotf_cfg.enable_eotf_boost;
            next_eotf_en    = eotf_cfg.enable_eotf_boost;
            prev_timing_val = prev_eotf_cfg.hook_timing;
            next_timing_val = eotf_cfg.hook_timing;
            log_ui_change = (prev_bloom_en != next_bloom_en) ||
                            (prev_eotf_en != next_eotf_en) ||
                            (prev_timing_val != next_timing_val);
            g_eotf_cfg = eotf_cfg;
#endif
            g_cfg = cfg;
            if (need_force_renodx_sync && g_cfg.sync_renodx)
                UpdateRenoDXSyncLocked(true);
#if WUWA_INCLUDE_EOTF
            save_job = PrepareSaveSettingsLocked(runtime, prev_glare_cfg, prev_eotf_cfg);
#else
            save_job = PrepareSaveSettingsLocked(runtime, prev_glare_cfg);
#endif
        }
#if WUWA_INCLUDE_EOTF
        if (log_ui_change) {
            RecordEotfFlightEvent("UI toggle: bloom=%d->%d eotf=%d->%d timing=%d->%d",
                                  prev_bloom_en ? 1 : 0, next_bloom_en ? 1 : 0,
                                  prev_eotf_en ? 1 : 0, next_eotf_en ? 1 : 0,
                                  prev_timing_val, next_timing_val);
        }
#endif
        DispatchPendingSettingsSave(runtime, std::move(save_job), coalesce_drag);
    }
}

} // namespace wuwa_glare_internal

using namespace wuwa_glare_internal;

// ============================================================================
// DLL Entry Point
// ============================================================================

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID) {
    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        g_self_module = hModule;
        if (!reshade::register_addon(hModule))
            return FALSE;
        RefreshModuleCrossLocks();
        reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
        reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::register_event<reshade::addon_event::init_effect_runtime>(OnInitEffectRuntime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyEffectRuntime);
        reshade::register_event<reshade::addon_event::destroy_command_queue>(OnDestroyCommandQueue);
        reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
        reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
#if WUWA_INCLUDE_EOTF
        reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
        reshade::register_event<reshade::addon_event::init_resource_view>(OnInitResourceView);
#endif
        reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
        reshade::register_event<reshade::addon_event::init_command_list>(OnInitCommandList);
        reshade::register_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
        reshade::register_event<reshade::addon_event::reset_command_list>(OnResetCommandList);
        reshade::register_event<reshade::addon_event::destroy_command_list>(OnDestroyCommandList);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
        reshade::register_event<reshade::addon_event::begin_render_pass>(OnBeginRenderPass);
        reshade::register_event<reshade::addon_event::end_render_pass>(OnEndRenderPass);
        reshade::register_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
        reshade::register_event<reshade::addon_event::bind_descriptor_tables>(OnBindDescriptorTables);
        reshade::register_event<reshade::addon_event::push_constants>(OnPushConstants);
        reshade::register_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
        reshade::register_event<reshade::addon_event::barrier>(OnBarrier);
        reshade::register_event<reshade::addon_event::draw>(OnDraw);
        reshade::register_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
#if WUWA_INCLUDE_EOTF
        reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
        reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
#endif
        reshade::register_event<reshade::addon_event::execute_command_list>(OnExecuteCommandList);
        reshade::register_event<reshade::addon_event::present>(OnPresent);
#if WUWA_INCLUDE_EOTF
        reshade::register_event<reshade::addon_event::reshade_begin_effects>(OnReShadeBeginEffects);
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(OnReShadeFinishEffects);
#endif
        reshade::register_event<reshade::addon_event::reshade_present>(OnReShadePresent);
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnReShadeOpenOverlay);
        reshade::register_overlay(kOverlayTitle, DrawSettingsOverlay);
        break;

    case DLL_PROCESS_DETACH:
        fo32_runtime::OnDllDetachAsyncIniSaver();
        SetOverlayTextTrackerRegistered(false);
#if WUWA_INCLUDE_EOTF
        g_shot_ctrl.CancelAndUnregister(OnSuppressScreenshotOverlay);
#endif
        reshade::unregister_overlay(kOverlayTitle, DrawSettingsOverlay);
        reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(OnReShadeOpenOverlay);
        reshade::unregister_event<reshade::addon_event::reshade_present>(OnReShadePresent);
#if WUWA_INCLUDE_EOTF
        reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(OnReShadeFinishEffects);
        reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(OnReShadeBeginEffects);
#endif
        reshade::unregister_event<reshade::addon_event::present>(OnPresent);
        reshade::unregister_event<reshade::addon_event::execute_command_list>(OnExecuteCommandList);
#if WUWA_INCLUDE_EOTF
        reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegion);
        reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
#endif
        reshade::unregister_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
        reshade::unregister_event<reshade::addon_event::draw>(OnDraw);
        reshade::unregister_event<reshade::addon_event::barrier>(OnBarrier);
        reshade::unregister_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
        reshade::unregister_event<reshade::addon_event::push_constants>(OnPushConstants);
        reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(OnBindDescriptorTables);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
        reshade::unregister_event<reshade::addon_event::end_render_pass>(OnEndRenderPass);
        reshade::unregister_event<reshade::addon_event::begin_render_pass>(OnBeginRenderPass);
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
        reshade::unregister_event<reshade::addon_event::destroy_command_list>(OnDestroyCommandList);
        reshade::unregister_event<reshade::addon_event::reset_command_list>(OnResetCommandList);
        reshade::unregister_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
        reshade::unregister_event<reshade::addon_event::init_command_list>(OnInitCommandList);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
        reshade::unregister_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
#if WUWA_INCLUDE_EOTF
        reshade::unregister_event<reshade::addon_event::init_resource_view>(OnInitResourceView);
        reshade::unregister_event<reshade::addon_event::init_resource>(OnInitResource);
#endif
        reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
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
