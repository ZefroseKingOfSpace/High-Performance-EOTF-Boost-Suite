# FO32U2P High-Performance EOTF Boost + WuWa Glare Unified Add-on

Source for the primary **unified Pre-Frame-Generation FO32U2P (`F06`) HDR EOTF Brightness Boost** add-on (plus the bundled *Wuthering Waves* GlareBloom bonus from this project's original scope), targeting **ReShade `6.8.0`** (`API v20`, `Dear ImGui 19250`) on DirectX 12.

> [!CAUTION]
> **Anti-Cheat & Account Ban Risk (Kuro Games / Tencent ACE)**
>
> *Wuthering Waves* uses **Anti-Cheat Expert (ACE)** (`SGuard64.exe`), a kernel-level anti-cheat.
> - Loading ReShade with add-on support (`d3d12.dll` / `dxgi.dll`) or `.addon64` files is **not whitelisted by Kuro Games or ACE**, violates Terms of Service, and carries real risk of startup blocks, disconnects, or permanent account bans.
> - Do **not** load `.addon64` files in other kernel anti-cheat games (`EAC`, `BattlEye`, `Riot Vanguard`, etc.) unless explicitly allowed.
> - This project includes **zero** anti-cheat bypasses. Use strictly at your own risk.

---

## What This Folder Builds

Running `build.bat` from the repository root compiles `addon_main.cpp` in this folder into two `.addon64` builds:

1. **`output\WuWa_GlareBloom_EOTF.addon64`** (`/DWUWA_INCLUDE_EOTF=1` — **Primary Recommended Build**):
   - Runs the **FO32U2P (`F06`) HDR EOTF Brightness Boost** **once per real native frame before NVIDIA DLSS Multi Frame Generation (`2× / 3× / 4× / 5× / 6×`)** (`0.120 ms` `Fast` / `0.199 ms` `Full` at 4K HDR10 via SM6.0 color-space specialization; `0.324 ms` combined when optional Extra HDR Glow is ON) — supporting `Automatic (Before Frame Gen)`, `Before HUD (3D World Only - Fastest)` (with zero-overshoot `hudHardCut`, TV/hologram video-over-3D isolation, and Main Screen `1/1` proxy-ring stability), and `Force Standard (After Frame Gen)` — alongside zero-wait Streamline fence safety, edge-tracked `HotkeyEdgeTracker`, RenoDX preset & `WuWaBloom` read-sync, zero-flicker Deferred Clean-Frame ReShade Screenshots, built-in **English / Simplified Chinese** UI switch, and the bundled *Wuthering Waves* GlareBloom bonus (`+0.016 ms` built-in Stage 1 glare + zero-cost `0%–200%` hardware **`Bloom Intensity (%)`** slider, automatically hidden whenever RenoDX is detected to prevent double-scaling). Automatically stands down Stage 3 EOTF Boost with zero EOTF VRAM overhead on SDR displays while keeping GlareBloom Stages 1 & 2 active.
   - *(Keeps the `WuWa_GlareBloom_EOTF.addon64` filename so existing users upgrading don't end up with duplicate add-on files.)*
2. **`output\WuWa_GlareBloom.addon64`** (`/DWUWA_INCLUDE_EOTF=0` — **GlareBloom-Only Bonus, SDR & HDR**):
   - Builds only the *Wuthering Waves* eye-glare upgrade (`+0.016 ms`, plus a zero-cost `0%–200%` hardware **`Bloom Intensity (%)`** slider that automatically hides whenever RenoDX is detected, showing live synced `WuWaBloom` with zero double-scaling) and optional Extra HDR Glow overlay (`0.315 ms` PQ / `0.365 ms` scRGB when ON, `0` VRAM when OFF, zero EOTF boost code compiled in), automatically adapting to both **SDR** (including 8-bit/10-bit Pre-UI Before-HUD hooking) and **HDR** with zero manual configuration.

## Tested Setup & Monitor Note

- **Tested Setup:** Live-tested on **RTX 5070 Ti + Gigabyte AORUS FO32U2P (`F06`, 4K 240 Hz HDR10)** in *Wuthering Waves* 4.0 with **NVIDIA DLSS Frame Generation `3×`**, **[WuWa Enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)** (`v4.0.3.0`, by `ItsTheSewerRat`), and **RenoDX** (`v0.2026.1231.117`) on **ReShade `6.8.0`**.
- **Other OLED Monitors:** Tuned only for the **Gigabyte AORUS FO32U2P (`F06`)** (`HDR Peak 1000`). If you use a different OLED monitor, adjust the Monitor Profile table in `shared/fo32u2p_f06_eotf_core.hlsli` (and matching defaults in `shared/fo32u2p_eotf_runtime.hpp`) yourself or ask an AI to generate a curve for your monitor.

## Building from Source

Run `build.bat --no-pause` (or `build.bat --check --no-pause`) from the repository root with **Visual Studio + Windows 10/11 SDK** installed.
