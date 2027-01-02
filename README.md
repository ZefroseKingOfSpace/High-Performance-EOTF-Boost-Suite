# High-Performance EOTF Boost Suite (Add-on + .fx)

> **简体中文：** [阅读中文说明 (README.zh-CN.md)](README.zh-CN.md) — Both add-ons have an **English / 中文** button right at the top of the menu (Chinese translation by **chain_wAw (with DeepSeek)**).

A faster HDR brightness boost for **Gigabyte AORUS FO32U2P (`F06`)** OLED monitors that **keeps your FPS high when using NVIDIA DLSS Frame Generation**.

It also includes **GlareBloom** for *Wuthering Waves* (a cleaner, more natural eye-glare bloom upgrade + optional extra glow that **works automatically in both SDR and HDR**), which is where this project originally started before growing into a full brightness-boost add-on.

> [!CAUTION]
> **Anti-Cheat Warning (Wuthering Waves / Tencent ACE)**
>
> *Wuthering Waves* uses **Anti-Cheat Expert (ACE)** (`SGuard64.exe`), a kernel-level anti-cheat.
> - ReShade with add-on support (`d3d12.dll` / `dxgi.dll`) and `.addon64` files are **not whitelisted by Kuro Games or ACE**, break the Terms of Service, and can lead to startup blocks, kicks, or permanent bans.
> - Don't use `.addon64` files in other kernel anti-cheat games (`EAC`, `BattlEye`, `Riot Vanguard`, etc.) unless the devs explicitly allow it.
> - There are **zero** anti-cheat bypasses here, and nothing installs itself into your game folder. Use strictly at your own risk.

> [!NOTE]
> **Quick Transparency Note:** I'm **not a programmer**. The code, shaders, and build scripts here were written by AI (**Google Antigravity**) based on my direction and live 4K HDR testing on my FO32U2P. Developers are welcome to inspect the code or open issues/PRs.

---

## Quick Pick — Which File Should I Use?

Download **`High-Performance-EOTF-Boost-Suite_Release.zip`** from the **[Releases](https://github.com/ZefroseKingOfSpace/High-Performance-EOTF-Boost-Suite/releases/latest)** page (or grab a single file directly from Releases), then pick **one** option:

| What You Want | File to Copy | Where to Put It |
| :--- | :--- | :--- |
| **Brightness Boost + WuWa GlareBloom** *(Best for WuWa + DLSS FG)* | `WuWa_GlareBloom_EOTF.addon64` | Next to `d3d12.dll` / `dxgi.dll` in `Client\Binaries\Win64\` |
| **Standalone Brightness Boost** *(Experimental, other HDR games)* | `FO32U2P_EOTF_PreFG.addon64` | Next to ReShade in single-player / non-anti-cheat games |
| **Standard `.fx` Shaders** *(No ReShade add-on support needed; `GlareBloom.fx` works in SDR & HDR)* | `EOTF_Boost_FO32U2P_F06_v3.fx` *(+ optional `GlareBloom.fx`)* | `reshade-shaders\Shaders\` *(put `GlareBloom` **above** `EOTF_Boost`)* |
| **WuWa GlareBloom Only** *(Works in **SDR & HDR** — no brightness boost)* | `WuWa_GlareBloom.addon64` | Next to `d3d12.dll` / `dxgi.dll` in `Client\Binaries\Win64\` |

*(Note: `WuWa_GlareBloom_EOTF.addon64` keeps its original filename so anyone updating doesn't end up with two conflicting add-on files.)*

**3 Quick Install Tips:**
1. Use **ReShade `6.8.0` only** — don't update to `6.9.0+` or RenoDX's menu will disappear.
2. Only drop in **one** `.addon64` file. If you used `.fx` shaders before, uncheck them in ReShade so you don't double-boost brightness.
3. In the WuWa add-on's **Hook Timing** dropdown: **`Automatic (Before Frame Gen)`** *(default)* boosts the game, HUD, and menus before Frame Gen; **`Before HUD (3D World Only - Fastest)`** is the fastest mode and leaves the gameplay HUD at normal brightness while still boosting menus and cutscenes.

---

## Why Use the Add-on Instead of a Normal `.fx` Shader?

Normal ReShade `.fx` shaders run **after** Frame Generation, which forces your GPU to redo the brightness boost on every single generated frame (`2×`, `3×`, `4×`, `5×`, `6×`).

This add-on runs **before** Frame Generation so your GPU only does the work **once per real frame** — staying flat at around **`0.12–0.20 ms`** at 4K (RTX 5070 Ti), roughly **`5×–8×` faster** than running `.fx` shaders at `3×` Frame Gen. Even with Frame Gen turned off, the add-on cuts shader GPU time roughly in half.

**Why does our standalone `v3.fx` take slightly longer than the older `shansolox 5.8.7 .fx`?**
Our `v3.fx` adds deep-shadow protection (so OLED dark areas don't wash out), accurate highlight color protection on by default, clean screenshot bypass, and tighter HDR10 / Windows HDR consistency. **The Pre-FG add-on gives you all of those upgrades while running `4×–7×` faster than even the older `.fx` shader.**

![Why Our Add-on Stays Fast With Frame Generation (1x to 6x)](docs/images/01_framegen_scaling_eotf.png)

![4K HDR GPU Cost at 3x Frame Gen: Add-on vs. Standard .fx Shaders](docs/images/02_head_to_head_4k_speedup.png)

![Visual Quality and Features: v1.4.0 Suite vs. Legacy .fx Shader](docs/images/04_optical_accuracy_vs_upstream.png)

![How the Suite Works: EOTF Brightness Boost and WuWa GlareBloom](docs/images/03_wuwa_glarebloom_and_eotf_pipeline.png)

---

## Wuthering Waves GlareBloom — Visual Comparisons

Built right into `WuWa_GlareBloom_EOTF.addon64` (and available on its own in `WuWa_GlareBloom.addon64` / `GlareBloom.fx`), **GlareBloom** replaces *Wuthering Waves*' hazy stock bloom in-place (**`+0.016 ms`**) with crisp, natural eye-glare halos. It also includes an optional **Extra HDR Glow Overlay** (off by default) if you want extra punch on lights and abilities without glowing over your HUD or menus.

**Playing in SDR?** GlareBloom works great in **both SDR and HDR** and configures itself automatically for SDR — no manual settings changes needed (and if you use `WuWa_GlareBloom_EOTF.addon64` on an SDR monitor, the HDR brightness boost automatically turns itself off while GlareBloom stays active).

> **Want to zoom in on the full-resolution shots yourself?**
> Browse all 13 original screenshots right here on GitHub in **[`docs/images/comparisons/`](docs/images/comparisons/)**, or download them all in one zip via **[`WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip`](https://github.com/ZefroseKingOfSpace/High-Performance-EOTF-Boost-Suite/releases/download/v1.4.0/WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip)** on the Releases page.
> *(Percentages like `60%` and `100%` are the game's bloom intensity setting, not the add-on's blend slider.)*

![GlareBloom vs. Vanilla Bloom — Neon City (60% and 100% Game Bloom Intensity)](docs/images/05_glarebloom_vs_vanilla_neon_city.png)

![GlareBloom vs. Vanilla Bloom — Courtyard Pillars (60% and 100% Game Bloom Intensity)](docs/images/06_glarebloom_vs_vanilla_courtyard.png)

![Optional Extra HDR Glow Overlay — Off vs. On (Cathedral and Neon City)](docs/images/07_extra_hdr_glow_overlay.png)

---

## Tested Setup & Important Notes

- **What I Actually Tested On:** **RTX 5070 Ti** + **Gigabyte AORUS FO32U2P (`F06`, 4K 240 Hz HDR10)** playing ***Wuthering Waves* 4.0** at 4K with **NVIDIA DLSS Frame Gen `3×`** (supports `2×–6×`), **[WuWa Enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)** (by `ItsTheSewerRat`), **RenoDX (Passthrough Mode)**, and **ReShade `6.8.0`**.
- **Other Setups Are Untested:** I've only tested NVIDIA DLSS Frame Generation in *Wuthering Waves*. AMD FSR FG, Intel XeSS FG, Lossless Scaling, driver Frame Gen, and other games are untested (`FO32U2P_EOTF_PreFG.addon64` is marked **Experimental**). One community member did report that the **RTX 5090 `sm86` DLSS-to-XeSS** plugin works fine alongside this add-on.
- **Have a Different OLED Monitor?** Every OLED monitor dims differently, and this curve is tuned only for the **FO32U2P (`F06`, `HDR Peak 1000`)**. If you have a different monitor — or just prefer a different look — **adjust the settings yourself or ask an AI to build a custom curve for your monitor** (all monitor constants live in one block at the top of `shared/fo32u2p_f06_eotf_core.hlsli`).

---

<details>
<summary><strong>Detailed Features, Controls & Language Notes</strong></summary>

### UI, Hotkeys & Language
- **RenoDX Sync (WuWa Add-on):** Section `1. Display Brightness & RenoDX Sync` handles automatic sync from RenoDX along with one shared `Peak Brightness Limit (Nits)` slider (used by both EOTF Boost and Extra Glow), `Game Brightness / Paper White (Nits)`, calibration-only `Pre-UI Calibration Scale (Nits)`, and manual `Pre-UI Gamma Curve` (`sRGB` / `2.2` / `2.4`) when Sync is turned off. Unchecking Sync copies your last synced RenoDX values into the manual sliders cleanly with no brightness jump and stops background polling.
- **Highlight Color Protection:** `Protect Rich Colors in Highlights` is **On** by default at `100%` so bright reds, fire, and neon don't shift yellow near Peak 1000. Dial it down or turn it off anytime if you prefer brighter clipped highlights.
- **Reliable Hotkeys & Full Reset:** Uses edge-tracked hotkey detection with a click-to-capture button (`Press any key...`) so fast taps don't drop. Clicking `Reset All Settings to Defaults` resets sliders, toggles, and keybinds.
- **English / Simplified Chinese Switch (Add-ons Only):** Saves to `ReShade.ini` -> `[FO32U2P_UI] UILanguage`. On English Windows, if Chinese characters show as question marks, set `C:\Windows\Fonts\msyh.ttc` (Microsoft YaHei) under ReShade's **Settings -> User Interface -> Font**.
- **Duplicate Add-on Protection:** If two `.addon64` files from this suite are loaded at once, one automatically yields so brightness never double-applies.

### What's Inside Each File
- **`WuWa_GlareBloom_EOTF.addon64`** *(DX12 — Unified Pre-FG EOTF Boost + WuWa GlareBloom)*
  - Source: [addons/eotf_boost_wuwa_unified/](addons/eotf_boost_wuwa_unified/README.md).
  - Supports **Automatic (Before Frame Gen)** *(default — 2 zero-copy UAV passes per native frame before `2×–6×` DLSS FG, auto-falling back to Standard when FG is off)*, **`Before HUD (3D World Only - Fastest)`** *(1 pass per native frame; leaves gameplay HUD unboosted in HDR10 & scRGB, feeds linear Post-UI HUD APL delta with zero-overshoot `hudHardCut`, keeps in-world TV/hologram screens from breaking 3D-only mode, stays flicker-free on the Main Screen `1/1` proxy ring, and auto-boosts 2D menus & fullscreen cutscenes)*, and **Force Standard (After Frame Gen)**.
  - Includes compile-time specialized SM6.0 PQ/scRGB compute pipelines, zero-wait cross-queue Streamline fence safety, 2D `32×4` symmetric bilateral highlight contrast, `18×18` groupshared HDR-CAS sharpening, smooth `Overall Boost Strength (Master)` (`0.00–2.00`), live GPU telemetry (`ms/call`, `ms/pres`, `%`), `Log 2s Pre-FG Diagnostics` with a 32-entry Retroactive Flight Recorder, and **zero-flicker Deferred Clean-Frame ReShade Screenshots** across `1×–6×` FG, active `.fx` chains, `SaveBeforeShot`, and `SaveOverlayShot`.
- **`FO32U2P_EOTF_PreFG.addon64`** *(DX12 + DX11 — Experimental Standalone Pre-FG Add-on)*
  - Source: [addons/eotf_boost_standalone_experimental/README.md](addons/eotf_boost_standalone_experimental/README.md).
  - Standalone FO32U2P `F06` Pre-FG EOTF Boost (`16` signed SM6.0 DXIL stages + `7` SM5.0 DXBC stages) without WuWa-specific hooks, including hardened DX11 state save/restore, `HDR Signal Mode` selector with `IDXGIOutput6` fallback, and Enhanced Barriers safety fallback.
- **`shaders/EOTF_Boost_FO32U2P_F06_v3.fx`** *(Standalone `.fx` Shader)*
  - 20-anchor (`3%–100%` APL) monotone PCHIP FO32U2P `F06` curve (up to `4000` nits), critically-damped wall-clock temporal APL tracker (`0.00%` drift across `45–240 FPS`), `Fast` vs. `Full` quality modes, `0.000`-nit QD-OLED black floor with sub-1-nit Vlachos TPDF shadow dithering, BT.2100 `ICtCp` constant-hue highlight color protection (`0.11°` avg / `0.18°` max PQ hue error, `0.999+` chroma retention), 12-band fine tuning, optional HDR-CAS sharpening, clean screenshot bypass, and split-screen compare.
- **`WuWa_GlareBloom.addon64` & `shaders/GlareBloom.fx`** *(WuWa Eye-Glare Bonus — Automatic SDR & HDR)*
  - **Stage 1 (`+0.016 ms`, zero extra passes):** Replaces UE4 `BloomCombinePS` (`0xA46C7647` + legacy `0x49CAEB7B`) with a CIE 146:2002 / Stiles–Holladay dual-lobe ocular glare curve (`Off / 25% / 50% / 75% / 100%`) pre-tonemap (works identically in SDR and HDR), plus a built-in `0%–200%` **`Bloom Intensity (%)`** hardware blend-factor slider (`0.00 ms` extra GPU cost) when RenoDX isn't loaded — automatically hidden whenever RenoDX is detected (showing RenoDX's live synced `WuWaBloom` level with zero double-scaling).
  - **Stage 2 (Default Off, `0` VRAM when off):** Optional 5-mip SM6.0 compute pyramid (`1/2` to `1/32`) with automatic **SDR / HDR10 PQ / scRGB** detection (including 8-bit & 10-bit SDR Before-HUD hooking, automatic stale-HDR RenoDX bypass in SDR, specialized PQ/scRGB pipelines, and dark-PQ TPDF anti-banding dithering), `18×18` groupshared linear `2×2` quad extraction, constant-luminance CIE-`xy` `Glow Color Richness`, `Skip Videos & Cutscenes (3D Scenes Only)` on by default, ray-tracing sparkle filter, and optional RenoDX preset sync. `GlareBloom.fx` also auto-detects SDR/HDR from ReShade with SDR-scaled edge HUD protection.

</details>

<details>
<summary><strong>Technical Specs, Exact 4K RTX 5070 Ti GPU Timings (ms) & RenoDX Compatibility</strong></summary>

### Exact Tested Stack & Monitor OSD Baseline
- **Live Stack:** RTX 5070 Ti + Gigabyte AORUS FO32U2P (`F06`, 4K 240 Hz HDR10), *Wuthering Waves* 4.0 at 4K, DLSS Performance (Preset M) / DLSS-RR (Preset F Transformer Gen 2), NVIDIA DLSS Frame Generation `3×`, **WuWa Enhancer `v4.0.3.0`**, **RenoDX `v0.2026.1231.117`** (Passthrough Mode; includes `106` recompiled `2026-12-31` Output/Tonemapper DXIL hashes; also live/hash-verified with `v0.2026.1227.938`, `v0.2026.1225.0438`, `v0.2026.1224.406`, `v0.2026.1218.935`, and `v0.2026.1213.2309`), and **ReShade `6.8.0`** (`API v20`, `Dear ImGui v1.92.5-docking` / `19250`).
- **FO32U2P (`F06`) OSD Baseline:** `HDR Peak 1000`, `Contrast = 50`, `Dark / Light / Color Enhance = Off` (`1000`-nit defaults, adjustable up to `4000` nits).
- **Custom OLED Curves:** All monitor constants live in one top-of-file **Monitor Profile block** in `shared/fo32u2p_f06_eotf_core.hlsli` (plus matching defaults at the top of `shared/fo32u2p_eotf_runtime.hpp`).

### Control-First 4K (`3840×2160`) Offline D3D12 Arena Measurements (`RTX 5070 Ti`, `v1.4.0` hardware `ID3D12QueryHeap` avg + `1%` worst `ms`)
*(Measured against effect-off Control `Raw_NoEffect_1x = 0.000 ms`, `ShotDiff = 0.000000`, `Blk0 = 0.000000 nits` across all rows; `79/79` D3D12+D3D11 regression gates PASS; live in-game timings depend on scene load and driver settings.)*

| Pass / Mode | Format | Avg GPU (`ms`) | `1%` Worst (`ms`) | Copy (`ms`) | Comparison vs. `.fx` / Control |
| :--- | :---: | ---: | ---: | ---: | :--- |
| **Stage 3 Pre-FG EOTF `Fast`** | PQ / scRGB | **`0.120 / 0.114`** | `0.190 / 0.182` | **`0.000`** | **`6.8×–8.3×` faster** (`~85%–88%` less) vs. `3×` `v3.fx`; `5.0×–7.0×` vs. legacy `.fx` |
| **Stage 3 Pre-FG EOTF `Full`** *(default)* | PQ / scRGB | **`0.199 / 0.198`** | `0.266 / 0.370` | **`0.000`** | **`5.3×–6.2×` faster** (`~81%–84%` less) vs. `3×` `v3.fx`; `4.0×` vs. legacy `.fx` |
| **Stage 3 Pre-FG EOTF `Full + Sharpen`** | PQ / scRGB | **`0.328 / 0.383`** | `0.510 / 0.455` | `0.049 / 0.095` | **`~43%–49%` less** even vs. `1×` `v3.fx` (`0.640 / 0.677 ms`) |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`1×` Native)** | PQ (`Fast / Full`) | `0.272 / 0.358` | `0.284 / 0.374` | `0.039 / 0.038` | ReShade `.fx` baseline (no FG) |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`3×` Post-FG)** | PQ (`Fast / Full`) | `0.819 / 1.064` | `1.018 / 1.276` | `0.118 / 0.118` | Repeats across all `3×` generated frames |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`3×` Post-FG)** | scRGB (`Fast / Full`) | `0.951 / 1.224` | `1.163 / 1.415` | `0.257 / 0.254` | Repeats across all `3×` generated frames |
| **Legacy `shansolox 5.8.7 .fx` (`3×` Post-FG, paired)** | PQ (`Fast / Full`) | `0.627 / 0.814` | — | — | Paired audit (`0.792 ms` scRGB `Fast`); no shadow/shot guard or default-On `ICtCp` |
| **Stage 1 `BloomCombinePS` Control (Stock UE4)** | FP16 1080p | `0.0155` | — | `0.000` | Stock game shader |
| **Stage 1 `BloomCombinePS` CIE 146:2002 `100%`** | FP16 1080p | **`0.0310`** | — | `0.000` | **`+0.0155 ms`** (`~97%` less / `~35×` lighter than `3×` `.fx`) |
| **Stage 2 `WuWaAddon_Stage2_Off_1x`** *(default)* | PQ / scRGB | **`0.000`** | `0.000` | `0.000` | `0` VRAM allocated |
| **Stage 2 `WuWaAddon_Stage2_Glow_1x`** *(Extra Glow ON)* | PQ / scRGB | **`0.315 / 0.365`** | `0.494 / 0.706` | `0.079 / 0.141` | **`3.0×–3.5×` faster** than `3×` Post-FG `GlareBloom.fx` |
| **Unified `Stage 2 Glow ON + Stage 3 Pre-FG Fast`** | PQ / scRGB | **`0.324 / 0.314`** | `0.487 / 0.371` | **`0.000`** | **`5.9×–6.5×` faster** (`-83%` to `-85%`) than both `.fx` shaders under `3×` FG |
| **Unified `Stage 2 Glow ON + Stage 3 Full+Shp`** | PQ / scRGB | **`0.509 / 0.544`** | `0.678 / 0.609` | `0.042 / 0.080` | All 3 stages + sharpening in a single Pre-FG pass |
| **`GlareBloom.fx` (`1×` / `3×` Post-FG)** | PQ | `0.369 / 1.102` | `0.548 / 1.317` | `0.029 / 0.098` | Post-FG scales `~3×` under `3×` FG |
| **`GlareBloom.fx` (`1×` / `3×` Post-FG)** | scRGB | `0.358 / 1.076` | `0.369 / 1.091` | `0.062 / 0.191` | Post-FG scales `~3×` under `3×` FG |

### RenoDX & ReShade `6.8.0` Notes
- **ABI Pin:** ReShade `6.8.0` (`API v20`, `Dear ImGui v1.92.5-docking` / `19250`).
- **DXIL Hashes:** Includes WuWa 4.0 UI and Output/Tonemapper replacement hashes alongside legacy 3.x hashes; UE4 `BloomCombinePS` (`0xA46C7647`) has zero conflicts.
- **Load Order:** RenoDX automatically adds itself to `[ADDON] LoadFromDllMain` in `ReShade.ini`; our add-ons do **not** require `LoadFromDllMain` and coexist cleanly with **WuWa Enhancer `v4.0.3.0`**.

</details>

<details>
<summary><strong>Repository Layout & Building from Source (Visual Studio + Windows SDK)</strong></summary>

### Repository Layout
- `addons/eotf_boost_wuwa_unified/` — Unified **FO32U2P EOTF Boost + WuWa GlareBloom** add-on source (`WuWa_GlareBloom_EOTF.addon64` and `WuWa_GlareBloom.addon64`).
- `addons/eotf_boost_standalone_experimental/` — Standalone **FO32U2P EOTF Boost** add-on source (DX12 + DX11, `FO32U2P_EOTF_PreFG.addon64`).
- `shared/` — Shared FO32U2P EOTF HLSL/compute core, monitor profile table, Pre-FG engine, runtime, bilingual UI strings, and GlareBloom HLSL core.
- `shaders/` — Generated zero-`#include` `.fx` shaders (`EOTF_Boost_FO32U2P_F06_v3.fx`, `GlareBloom.fx`) and their templates in `shaders/src/`.
- `docs/images/` — README charts (`01–04`), GlareBloom showcases (`05–07`), and all 13 original full-resolution screenshots in [`docs/images/comparisons/`](docs/images/comparisons/).

### Building from Source
Requires only **Visual Studio 2022 / Build Tools** (Desktop development with C++, x64 `cl.exe`) and the **Windows 10/11 SDK** (`dxc.exe`, `dxil.dll`, `fxc.exe`). No CMake or Python needed.

```bat
build.bat
```

To check that all shared cores, `.fx` shaders, and compiled DXIL/DXBC headers match with zero drift:

```bat
build.bat --check
```

</details>

---

## Credits & Upstream Sources

- **Simplified Chinese UI Translation:** **chain_wAw (with DeepSeek)**
- **QD-OLED EOTF / ABL Compensation Lineage (MIT):** [DespairArdor/QD-OLED-APL-FIXER](https://github.com/DespairArdor/QD-OLED-APL-FIXER), [mspeedo/QD-OLED-APL-FIXER](https://github.com/mspeedo/QD-OLED-APL-FIXER), and [shansolox/QD-OLED-APL-FIXER](https://github.com/shansolox/QD-OLED-APL-FIXER)
- **Optical Measurements:** [RTINGS](https://www.rtings.com/) (Test Bench 2.1.2 Gigabyte AORUS FO32U2P `HDR Peak 1000` luminance data)
- **RenoDX & WuWa HDR Mod:** `shortfuse` ([clshortfuse/renodx](https://github.com/clshortfuse/renodx)), `wuwano`, and `spiwar`
- **WuWa Enhancer:** `ItsTheSewerRat` ([ItsTheSewerRat/rats-enhancer](https://github.com/ItsTheSewerRat/rats-enhancer))
- **ReShade SDK & Dear ImGui:** `crosire` ([crosire/reshade](https://github.com/crosire/reshade)) and Omar Cornut ([ocornut/imgui](https://github.com/ocornut/imgui))
- **Development:** Built with AI assistance via **Google Antigravity** under direction and live HDR testing by a non-programmer.
