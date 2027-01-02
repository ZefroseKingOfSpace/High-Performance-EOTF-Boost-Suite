# 高性能 EOTF 亮度增强套件（插件 + .fx 着色器）

> **English Version:** [Read the English README (README.md)](README.md) — 两款插件菜单顶部都自带 **English / 中文** 切换按钮（默认英文，简体中文界面由 **chain_wAw (with DeepSeek)** 翻译）。

一套专为 **技嘉 AORUS FO32U2P（`F06`）** OLED 显示器调校的高性能 HDR 亮度增强插件（另附 `.fx` 着色器），重点解决**开启 NVIDIA DLSS 帧生成时普通 ReShade `.fx` 掉帧**的问题。

此外，套件还附带了 **《鸣潮》GlareBloom**（更自然干净的眼部眩光升级 + 可选额外辉光，**同时自动支持 SDR 与 HDR**）—— 这也是本项目最早的起点，后来逐步演进成了这套高性能亮度增强套件。

> [!CAUTION]
> **反作弊与封号风险提示（《鸣潮》 / 腾讯 ACE）**
>
> 《鸣潮》使用内核级反作弊系统 **Anti-Cheat Expert (ACE)**（`SGuard64.exe`）。
> - 使用插件版 ReShade（`d3d12.dll` / `dxgi.dll`）或加载 `.addon64` **未获得库洛游戏或 ACE 白名单认可**，违反用户协议，可能导致启动被拦截、掉线甚至永久封号。
> - **切勿**在未明确允许的其他内核反作弊联机游戏（`EAC`、`BattlEye`、`Riot Vanguard` 等）中使用 `.addon64`。
> - 本项目**不包含任何反作弊绕过代码**，也不会自动修改游戏目录，使用风险请自行承担。

> [!NOTE]
> **透明说明：** 我**不是程序员**。这里的代码、着色器和构建脚本都是在我的方向把控与 FO32U2P 4K HDR 实机测试下，由 AI（**Google Antigravity**）编写完成的。欢迎开发者检查源码或提交 Issue / PR。

---

## 快速选择 — 我该用哪个文件？

前往 **[Releases](https://github.com/ZefroseKingOfSpace/High-Performance-EOTF-Boost-Suite/releases/latest)** 下载 **`High-Performance-EOTF-Boost-Suite_Release.zip`**（也可以直接下载单个文件），然后任选**一种**方案：

| 你的需求 | 复制的文件 | 放哪里 |
| :--- | :--- | :--- |
| **亮度增强 + 鸣潮 GlareBloom** *（鸣潮 + DLSS 帧生成首选）* | `WuWa_GlareBloom_EOTF.addon64` | 放在 `Client\Binaries\Win64\`，与 `d3d12.dll` / `dxgi.dll` 同目录 |
| **独立亮度增强插件** *（实验性，适用于其他 HDR 游戏）* | `FO32U2P_EOTF_PreFG.addon64` | 放在单机 / 无反作弊游戏的 ReShade 同目录 |
| **标准 `.fx` 着色器** *（不需要插件版 ReShade；`GlareBloom.fx` 同时支持 SDR 与 HDR）* | `EOTF_Boost_FO32U2P_F06_v3.fx` *（可选配 `GlareBloom.fx`）* | `reshade-shaders\Shaders\` *（把 `GlareBloom` 放在 `EOTF_Boost` **上面**）* |
| **只要鸣潮 GlareBloom** *（**支持 SDR 与 HDR** — 不含亮度增强）* | `WuWa_GlareBloom.addon64` | 放在 `Client\Binaries\Win64\`，与 `d3d12.dll` / `dxgi.dll` 同目录 |

*（注：`WuWa_GlareBloom_EOTF.addon64` 沿用旧文件名，方便老用户直接覆盖更新，不会多出冲突文件。）*

**3 条安装提示：**
1. 仅使用 **ReShade `6.8.0`** —— 别升级到 `6.9.0+`，否则 RenoDX 菜单会消失。
2. 目录里**只放一个** `.addon64`。如果之前用过 `.fx` 着色器，请在 ReShade 里取消勾选，避免重复提亮。
3. 鸣潮插件里的 **挂接时机**：**`自动（帧生成前）`** *（默认）*会同时增强画面、HUD 和菜单；**`HUD 之前（仅 3D 画面 — 最快）`** 速度最快，保持游戏内 HUD 不变亮，同时依然自动增强菜单和过场动画。

---

## 为什么用插件比普通 `.fx` 快这么多？

普通 ReShade `.fx` 着色器运行在帧生成**之后**，GPU 不得不对每个补出来的帧（`2×`、`3×`、`4×`、`5×`、`6×`）都重复算一遍亮度增强。

本插件运行在帧生成**之前**，每个真实游戏帧只算 **1 次** —— 在 4K（RTX 5070 Ti）下全程稳在 **`0.12–0.20 ms`** 左右，开启 `3×` 帧生成时比 `.fx` **快大约 `5×–8×`**；就算不开帧生成，着色器 GPU 耗时也能砍掉大约一半。

**为什么我们的独立版 `v3.fx` 比旧版 `shansolox 5.8.7 .fx` 稍微慢一点？**
因为 `v3.fx` 加入了深暗部保护（避免 OLED 暗部发灰）、默认开启的高光护色、自动隐藏增强的干净截图，以及更统一的 HDR10 / Windows HDR 表现。**而帧生成前插件在完整保留这些画质升级的同时，比旧版 `.fx` 还快 `4×–7×`。**

![为什么我们的插件在 1x 到 6x 帧生成下依然很快](docs/images/01_framegen_scaling_eotf.png)

![3x 帧生成下 4K HDR GPU 耗时对比：插件 vs 标准 .fx](docs/images/02_head_to_head_4k_speedup.png)

![画质与功能对比：v1.4.0 套件 vs 旧版 .fx 着色器](docs/images/04_optical_accuracy_vs_upstream.png)

![套件工作原理：EOTF 亮度增强与鸣潮 GlareBloom](docs/images/03_wuwa_glarebloom_and_eotf_pipeline.png)

---

## 《鸣潮》GlareBloom — 实机效果对比

直接内置于 `WuWa_GlareBloom_EOTF.addon64`（也有纯眩光版 `WuWa_GlareBloom.addon64` 与 `GlareBloom.fx`），**GlareBloom** 会原地把《鸣潮》发糊发白的原生泛光升级为通透自然的眼部眩光（仅 **`+0.016 ms`**）。如果想让灯光和技能更耀眼，还可以按需开启默认关闭的**额外 HDR 辉光叠加**，完全不会糊到 HUD 或菜单上。

**用 SDR 玩游戏也能用吗？** 可以！GlareBloom 在 **SDR 和 HDR 下都能直接正常工作**，且会自动适配 SDR，无需手动调任何设置（即使在 SDR 显示器上放了 `WuWa_GlareBloom_EOTF.addon64`，HDR 亮度增强也会自动关闭，GlareBloom 照常生效）。

> **想自己放大看全分辨率原图？**
> 可直接在 GitHub 打开全部 13 张原图 **[`docs/images/comparisons/`](docs/images/comparisons/)**，或者去 Releases 一键下载 **[`WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip`](https://github.com/ZefroseKingOfSpace/High-Performance-EOTF-Boost-Suite/releases/download/v1.4.0/WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip)**。
> *（图里的 `60%` / `100%` 指的是游戏内泛光强度，不是插件的混合滑块。）*

![GlareBloom 对比游戏原版泛光 — 霓虹夜景（60% 与 100% 游戏泛光强度）](docs/images/05_glarebloom_vs_vanilla_neon_city.png)

![GlareBloom 对比游戏原版泛光 — 庭院光柱（60% 与 100% 游戏泛光强度）](docs/images/06_glarebloom_vs_vanilla_courtyard.png)

![可选额外 HDR 辉光叠加 — 关闭 vs 开启（大教堂与霓虹夜景）](docs/images/07_extra_hdr_glow_overlay.png)

---

## 实测配置与注意事项

- **作者实测环境：** **RTX 5070 Ti** + **技嘉 AORUS FO32U2P（`F06`，4K 240 Hz HDR10）**，4K 运行 **《鸣潮》4.0**，搭配 **NVIDIA DLSS 帧生成 `3×`**（支持 `2×–6×`）、**[WuWa Enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)**（作者 `ItsTheSewerRat`）、**RenoDX（Passthrough 模式）** 与 **ReShade `6.8.0`**。
- **其他环境未经实测：** 作者只在《鸣潮》+ NVIDIA DLSS 帧生成下实测过。AMD FSR、Intel XeSS、Lossless Scaling、驱动补帧以及其他游戏均未实测（`FO32U2P_EOTF_PreFG.addon64` 标注为 **实验性 / Experimental**）。社区有用户反馈 **RTX 5090 的 `sm86` DLSS-to-XeSS** 插件可正常并行运行。
- **如果你用的是其他 OLED 显示器：** 每台 OLED 的亮度衰减曲线都不一样，这里仅针对 **FO32U2P（`F06`，`HDR Peak 1000`）** 调校。其他显示器用户建议**自行微调参数，或让 AI 针对你的显示器型号生成专属曲线**（所有显示器参数集中在 `shared/fo32u2p_f06_eotf_core.hlsli` 顶部）。

---

<details>
<summary><strong>详细功能、设置与语言说明</strong></summary>

### 界面、快捷键与语言
- **RenoDX 同步（鸣潮插件）：** 第 1 节（`1. 显示器亮度与 RenoDX 同步`）统一管理 RenoDX 同步、EOTF 与额外辉光共用的 `峰值亮度上限（尼特）`、`游戏亮度 / 纸白亮度（尼特）`、`UI 前校准基准（尼特）`，以及关闭同步时显示的手动 `UI 前伽马曲线`（`sRGB` / `2.2` / `2.4`）。关闭同步后会自动保留当前同步数值到手动滑块（无亮度跳变）并停止后台检查。
- **高光护色开关：** `保护高光中的鲜艳色彩` 默认开启（`100%`），防止红色、火焰和霓虹在 Peak 1000 附近偏黄发白；如果偏好更亮的高光可以随时调低或关闭。
- **高可靠快捷键与一键重置：** 采用边沿追踪快捷键检测与点击即录按钮，连按不漏触发；点击 **重置所有设置为默认值** 会连同快捷键一并清空。
- **中英文切换（仅插件）：** 设置保存在 `ReShade.ini` 的 `[FO32U2P_UI] UILanguage`。英文版 Windows 如显示问号，请在 ReShade 的 **Settings -> User Interface -> Font** 中选择 `C:\Windows\Fonts\msyh.ttc`（微软雅黑）。
- **多插件防冲突：** 同时放入两个 `.addon64` 时会自动避让，不会重复叠加。

### 各文件功能一览
- **`WuWa_GlareBloom_EOTF.addon64`** *（DX12 — 帧生成前 EOTF 增强 + 鸣潮眩光一体化插件）*
  - 源码：[addons/eotf_boost_wuwa_unified/](addons/eotf_boost_wuwa_unified/README.md)。
  - 支持 **自动（帧生成前）** *（默认：每原生帧 2 次零拷贝 UAV 通道，未开帧生成时自动回退）*、**`HUD 之前（仅 3D 画面 — 最快）`** *（每原生帧 1 次原地通道，HDR10/scRGB 均保持游戏 HUD 不变亮，零过冲 `hudHardCut`，自动区分 3D 场景内全息屏幕与全屏过场动画，主界面 `1/1` 代理环无闪烁，并自动增强 2D 菜单与过场动画）* 与 **强制标准模式（帧生成后）**。
  - 内置 SM6.0 特化计算管线、跨队列零等待 Streamline 围栏安全、2D `32×4` 对称双边高光滤波、`18×18` 共享内存 HDR-CAS 锐化、平滑主控倍率（`0.00–2.00`）、实时 GPU 耗时统计、32 条回溯诊断飞行记录器，以及支持 `1×–6×` 帧生成、外挂 `.fx` 链、`SaveBeforeShot` 与 `SaveOverlayShot` 的**零闪烁延迟干净帧截图**。
- **`FO32U2P_EOTF_PreFG.addon64`** *（DX12 + DX11 — 实验性独立帧生成前插件）*
  - 源码：[addons/eotf_boost_standalone_experimental/README.md](addons/eotf_boost_standalone_experimental/README.md)。
  - 不含鸣潮逻辑的独立版 FO32U2P `F06` 帧生成前亮度增强（`16` 个签名 SM6.0 DXIL + `7` 个 SM5.0 DXBC），支持加固 DX11 状态恢复、`HDR 信号模式` 选择与 `IDXGIOutput6` 回退、Enhanced Barriers 安全回退。
- **`shaders/EOTF_Boost_FO32U2P_F06_v3.fx`** *（独立 `.fx` 着色器）*
  - 20 锚点（`3%–100%` APL）单调 PCHIP 曲线（最高 `4000` 尼特）、`45–240 FPS` 零漂移临界阻尼追踪、`快速`/`完整` 模式、`0.000` 尼特纯黑位与亚 1 尼特 Vlachos TPDF 暗部抖动、BT.2100 `ICtCp` 恒定色相高光护色（PQ 平均色相误差 `0.11°` / 最大 `0.18°`）、12 段微调、可选 HDR-CAS 锐化、干净截图与分屏对比。
- **`WuWa_GlareBloom.addon64` 与 `shaders/GlareBloom.fx`** *（鸣潮眩光附赠功能 — 自动支持 SDR 与 HDR）*
  - **Stage 1（`+0.016 ms`，零额外通道）：** 在色调映射之前原地升级 UE4 `BloomCombinePS`（`0xA46C7647` + 旧版 `0x49CAEB7B`）为 CIE 146:2002 / Stiles–Holladay 双瓣眼部眩光曲线（`关闭 / 25% / 50% / 75% / 100%`），SDR 与 HDR 表现一致；未加载 RenoDX 时提供 `0%–200%` 硬件混合因子 **`泛光强度（%）`** 滑块（`0.00 ms` 额外 GPU 开销），检测到 RenoDX 时自动隐藏滑块（开启同步时实时显示 RenoDX 的 `WuWaBloom` 数值，零重复缩放）。
  - **Stage 2（默认关闭，关闭占 `0` 显存）：** 可选 5 级 SM6.0 计算辉光金字塔（自动识别 **SDR / HDR10 PQ / scRGB**，支持 8-bit/10-bit SDR 的 HUD 前挂接、SDR 下自动忽略残留 HDR RenoDX 亮度值、PQ/scRGB 特化管线与暗部 PQ TPDF 防色带抖动），支持恒亮度 CIE-`xy` 辉光色彩饱和度、默认开启的 `跳过视频与过场动画（仅 3D 场景）`、光追闪点过滤及可选 RenoDX 预设同步；`GlareBloom.fx` 同样自动识别 SDR/HDR 并自动按 SDR 白点保护边缘 HUD。

</details>

<details>
<summary><strong>技术参数、RTX 5070 Ti 4K 实测耗时（ms）与源码编译</strong></summary>

### 实测版本栈与显示器 OSD 基准
- **实测配置：** RTX 5070 Ti + 技嘉 AORUS FO32U2P（`F06`，4K 240 Hz HDR10），《鸣潮》4.0（4K、DLSS 性能档 Preset M / DLSS-RR Preset F Transformer Gen 2、NVIDIA DLSS 帧生成 `3×`），**WuWa Enhancer `v4.0.3.0`**，**RenoDX `v0.2026.1231.117`**（Passthrough 模式；已同步 `2026-12-31` 新编译的 `106` 个 Output/Tonemapper DXIL 哈希；亦完成 `v0.2026.1227.938`、`v0.2026.1225.0438`、`v0.2026.1224.406`、`v0.2026.1218.935`、`v0.2026.1213.2309` 实测/哈希验证），**ReShade `6.8.0`**（`API v20` / `Dear ImGui v1.92.5-docking` `19250`）。
- **FO32U2P（`F06`）OSD 基准：** `HDR Peak 1000`、`对比度 = 50`、`暗部 / 亮部 / 色彩增强 = 关闭`（默认 `1000` 尼特，最高可调至 `4000` 尼特）。
- **自定义 OLED 曲线：** 所有显示器专属参数集中于 `shared/fo32u2p_f06_eotf_core.hlsli` 顶部（以及 `shared/fo32u2p_eotf_runtime.hpp` 顶部对应默认值）。

### 4K (`3840×2160`) 离线 D3D12 测试台 GPU 耗时（RTX 5070 Ti，`v1.4.0` 硬件 `ID3D12QueryHeap` 平均 & `1%` 最差耗时 `ms`）
*（以无效果对照组 `Raw_NoEffect_1x = 0.000 ms` 为基准，全表 `ShotDiff = 0.000000`、`Blk0 = 0.000000` 尼特，`79/79` 项 D3D12+D3D11 回归门禁通过；实际游戏内表现取决于场景负载与驱动设置。）*

| 通道 / 模式 | 格式 | 平均 GPU (`ms`) | `1%` 最差 (`ms`) | 拷贝 (`ms`) | 对比 `.fx` / 对照组 |
| :--- | :---: | ---: | ---: | ---: | :--- |
| **Stage 3 帧生成前 EOTF `快速`** | PQ / scRGB | **`0.120 / 0.114`** | `0.190 / 0.182` | **`0.000`** | 比 `3×` `v3.fx` **快 `6.8×–8.3×`**（降耗约 `85%–88%`）；比旧版 `.fx` 快 `5.0×–7.0×` |
| **Stage 3 帧生成前 EOTF `完整`** *（默认）* | PQ / scRGB | **`0.199 / 0.198`** | `0.266 / 0.370` | **`0.000`** | 比 `3×` `v3.fx` **快 `5.3×–6.2×`**（降耗约 `81%–84%`）；比旧版 `.fx` 快 `4.0×` |
| **Stage 3 帧生成前 EOTF `完整 + 锐化`** | PQ / scRGB | **`0.328 / 0.383`** | `0.510 / 0.455` | `0.049 / 0.095` | 即使对比 `1×` `v3.fx`（`0.640 / 0.677 ms`）也**降耗 `43%–49%`** |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`1×` 原生)** | PQ (`快 / 完`) | `0.272 / 0.358` | `0.284 / 0.374` | `0.039 / 0.038` | ReShade `.fx` 基准（无帧生成） |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`3×` 帧生成后)** | PQ (`快 / 完`) | `0.819 / 1.064` | `1.018 / 1.276` | `0.118 / 0.118` | 对全部 `3×` 生成帧重复运行 |
| **`EOTF_Boost_FO32U2P_F06_v3.fx` (`3×` 帧生成后)** | scRGB (`快 / 完`) | `0.951 / 1.224` | `1.163 / 1.415` | `0.257 / 0.254` | 对全部 `3×` 生成帧重复运行 |
| **旧版 `shansolox 5.8.7 .fx`（`3×` 帧生成后，成对实测）** | PQ (`快 / 完`) | `0.627 / 0.814` | — | — | 成对审计（scRGB `快` `0.792 ms`）；无暗部/截图保护及默认 `ICtCp` 护色 |
| **Stage 1 `BloomCombinePS`（游戏原生 UE4）** | FP16 1080p | `0.0155` | — | `0.000` | 游戏原始着色器 |
| **Stage 1 `BloomCombinePS` CIE 146:2002 `100%`** | FP16 1080p | **`0.0310`** | — | `0.000` | **`+0.0155 ms`**（比 `3×` `.fx` **降耗约 `97%`**） |
| **Stage 2 额外辉光关闭** *（默认）* | PQ / scRGB | **`0.000`** | `0.000` | `0.000` | 分配 `0` 显存 |
| **Stage 2 额外辉光开启** *（HUD 前）* | PQ / scRGB | **`0.315 / 0.365`** | `0.494 / 0.706` | `0.079 / 0.141` | 比 `3×` 帧生成后 `GlareBloom.fx` **快 `3.0×–3.5×`** |
| **一体化 `Stage 2 辉光开 + Stage 3 快速`** | PQ / scRGB | **`0.324 / 0.314`** | `0.487 / 0.371` | **`0.000`** | 比 `3×` 帧生成后同时运行两款 `.fx` **快 `5.9×–6.5×`**（`-83%` 至 `-85%`） |
| **一体化 `Stage 2 辉光开 + Stage 3 完整+锐化`** | PQ / scRGB | **`0.509 / 0.544`** | `0.678 / 0.609` | `0.042 / 0.080` | 帧生成前单通道完成全部三级与锐化 |

### 仓库目录结构与从源码编译（Visual Studio + Windows SDK）
- `addons/eotf_boost_wuwa_unified/` — 一体化 **FO32U2P EOTF 亮度增强 + 鸣潮眩光** 插件源码（`WuWa_GlareBloom_EOTF.addon64` 与 `WuWa_GlareBloom.addon64`）。
- `addons/eotf_boost_standalone_experimental/` — 独立 **FO32U2P EOTF 亮度增强** 插件源码（DX12 + DX11，`FO32U2P_EOTF_PreFG.addon64`）。
- `shared/` — 单一真源 FO32U2P EOTF 核心、显示器曲线表、帧生成前引擎、运行时、双语文本与 GlareBloom 核心。
- `shaders/` — 零 `#include` 独立 `.fx` 着色器（`EOTF_Boost_FO32U2P_F06_v3.fx`、`GlareBloom.fx`）与模板（`shaders/src/`）。
- `docs/images/` — README 性能图表（`01–04`）、GlareBloom 实机对比图（`05–07`），以及全部 13 张全分辨率原图（[`docs/images/comparisons/`](docs/images/comparisons/)）。

仅需 **Visual Studio 2022 / Build Tools**（C++ 桌面开发，x64 `cl.exe`）与 **Windows 10/11 SDK**（`dxc.exe`、`dxil.dll`、`fxc.exe`），无需 CMake 或 Python：

```bat
build.bat
```

验证源码、模板与编译产物零漂移：

```bat
build.bat --check
```

</details>

---

## 致谢与上游来源

- **简体中文界面翻译：** **chain_wAw (with DeepSeek)**
- **QD-OLED EOTF / ABL 补偿源流（MIT）：** [DespairArdor/QD-OLED-APL-FIXER](https://github.com/DespairArdor/QD-OLED-APL-FIXER)、[mspeedo/QD-OLED-APL-FIXER](https://github.com/mspeedo/QD-OLED-APL-FIXER) 与 [shansolox/QD-OLED-APL-FIXER](https://github.com/shansolox/QD-OLED-APL-FIXER)
- **光学测量数据：** [RTINGS](https://www.rtings.com/)（Test Bench 2.1.2 技嘉 AORUS FO32U2P `HDR Peak 1000` 亮度数据）
- **RenoDX 与鸣潮 HDR 模组：** `shortfuse`（[clshortfuse/renodx](https://github.com/clshortfuse/renodx)）、`wuwano` 与 `spiwar`
- **WuWa Enhancer：** `ItsTheSewerRat`（[ItsTheSewerRat/rats-enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)）
- **ReShade SDK 与 Dear ImGui：** `crosire`（[crosire/reshade](https://github.com/crosire/reshade)）与 Omar Cornut（[ocornut/imgui](https://github.com/ocornut/imgui)）
- **开发方式：** 由非程序员作者主导方向与实机 HDR 测试，借助 **Google Antigravity** 协助完成。
