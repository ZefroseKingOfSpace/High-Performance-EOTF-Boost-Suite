# 高性能 EOTF 亮度增强套件（插件 + .fx 着色器）

> **English Version:** [Read the English README (README.md)](README.md) — 两款插件顶部均内置 **English / 中文** 语言切换按钮（默认英文；简体中文界面翻译由 **chain_wAw (with DeepSeek)** 贡献）。

一款高性能 HDR 亮度增强插件（另附独立 `.fx` 着色器），核心目的是**解决开启 NVIDIA DLSS 帧生成时普通 ReShade `.fx` 着色器掉帧的问题** —— 目前**仅针对技嘉 AORUS FO32U2P（`F06`）调校与实测**。

作为额外附赠功能，套件还打包了 **《鸣潮》GlareBloom（自然眼部眩光升级 + 可选额外 HDR 辉光）** —— 这是本项目最初的目标，后来逐步演进成了这套高性能亮度增强插件。

> [!CAUTION]
> **反作弊与封号风险提示（库洛游戏 / 腾讯 ACE）**
>
> 《鸣潮》使用内核级反作弊系统 **Anti-Cheat Expert (ACE)**（`SGuard64.exe`）。
> - 加载带插件支持的 ReShade（`d3d12.dll` / `dxgi.dll`）或 `.addon64` 插件**并未获得库洛游戏或 ACE 白名单认可**，违反用户协议，存在启动被拦截、掉线甚至永久封号的真实风险。
> - **切勿**在未明确允许的其他内核反作弊联机游戏（`EAC`、`BattlEye`、`Riot Vanguard` 等）中使用 `.addon64` 插件。
> - 本项目**不包含任何反作弊绕过代码**，也不会自动修改游戏目录。使用风险请自行承担。

> [!NOTE]
> **透明说明 — 作者并非程序员**
>
> 我**并不是程序员**。本仓库中的着色器、插件与构建脚本均是在我的方向把控与技嘉 AORUS FO32U2P 4K HDR 实机测试下，由 AI（**Google Antigravity**）编写完成。欢迎开发者审查源码、提交 Issue 或 PR —— 使用风险自负。

---

## 为什么用插件而不是 `.fx`？（性能与画质优势）

开发这套插件的核心原因就是**比普通 ReShade `.fx` 着色器帧率更高 —— 尤其是在开启 NVIDIA DLSS 帧生成时**：

- **为什么普通 `.fx` 更掉帧：** 普通 ReShade `.fx` 运行在帧生成**之后**，GPU 必须对**每一个生成帧（`2× / 3× / 4× / 5× / 6×`）**重复计算一遍亮度增强。本插件运行在帧生成**之前**，每个真实画面只算 **1 次**，从 `1×` 原生到 `6×` 多帧生成全程稳定在 **`0.12–0.20 ms`**。
- **实测 GPU 省耗（4K，RTX 5070 Ti 离线测试台 — 着色器耗时，非游戏总帧率）：**
  - **开启 `3×` DLSS 帧生成（核心使用场景）：**
    - 默认 `完整（Full）` 模式 **快 `5.3×–6.2×`**（降低约 `81%–84%` GPU 耗时：`0.199 ms` HDR10 / `0.198 ms` scRGB 对比 `v3.fx` 的 `1.064 / 1.224 ms`；比旧版 `shansolox 5.8.7 .fx` **快 `4.0×`**）。
    - `快速（Fast）` 模式 **快 `6.8×–8.3×`**（降低约 `85%–88%` GPU 耗时：`0.120 ms` HDR10 / `0.114 ms` scRGB 对比 `v3.fx` 的 `0.819 / 0.951 ms`；比旧版 `shansolox 5.8.7 .fx` **快 `5.0×–7.0×`**）。
    - **附赠《鸣潮》GlareBloom：** 内置眼部眩光仅增加 **`+0.016 ms`**（比 `3×` 帧生成下的 `GlareBloom.fx` **减少约 `97%` 耗时**）；即使在一体化插件中**同时开启**额外 HDR 辉光与 `快速` 亮度增强，也仅需 **`0.324 ms`**，比同时跑两款 `.fx`（`1.921 ms`）**快 `5.9×`（`-83%`）**。
  - **不开帧生成（`1×` 原生）：** `完整`模式 **降低约 `45%–53%` GPU 耗时**，`快速`模式 **降低约 `56%–65%`**。*（实际帧率收益取决于游戏是否受 GPU 瓶颈限制；在重度吃 CPU 且不开帧生成的游戏里，差距会小一些。）*
- **为什么我们的独立版 `v3.fx` 比旧版 `shansolox 5.8.7 .fx` 略慢一点？** 因为 `v3.fx` 额外加入了深暗部保护（保持 `0.12–1.51` 尼特暗部原封不动 `1.00×`，避免 OLED 发灰）、默认开启的高光色彩保护（防止霓虹过曝与偏色）、干净截图自动隐藏增强，以及更一致的 HDR10 / Windows HDR 表现 —— 而**我们的帧生成前插件在完整保留这些画质升级的同时，比旧版 `.fx` 还快 `4×–7×`**。
- **非 NVIDIA DLSS 帧生成未实测：** 作者**仅实测过 NVIDIA DLSS 帧生成**。其他补帧方案（AMD FSR、Intel XeSS、Lossless Scaling、驱动补帧）、不开帧生成或其他游戏均**未经实测**。

![为什么我们的插件在 1x 到 6x 帧生成下依然很快](docs/images/01_framegen_scaling_eotf.png)

![3x 帧生成下 4K HDR GPU 耗时对比：插件 vs 标准 .fx](docs/images/02_head_to_head_4k_speedup.png)

![画质与功能对比：v1.4.0 套件 vs 旧版 .fx 着色器](docs/images/04_optical_accuracy_vs_upstream.png)

![套件工作原理：EOTF 亮度增强与鸣潮 GlareBloom](docs/images/03_wuwa_glarebloom_and_eotf_pipeline.png)

---

## 《鸣潮》GlareBloom — 实机效果对比

直接内置于 `WuWa_GlareBloom_EOTF.addon64`（也提供独立版 `WuWa_GlareBloom.addon64` 与 `GlareBloom.fx`），**GlareBloom** 会原地升级《鸣潮》自带泛光（仅 **`+0.016 ms`**），将原版发糊发白的晕染变成更通透自然的眼部眩光；同时提供默认关闭的**额外 HDR 辉光叠加（Extra HDR Glow Overlay）**，在不污染 HUD 与菜单的前提下进一步增强灯光与技能的 HDR 发光层次。

> **想自己放大逐帧对比全分辨率原图？**
> 可直接在 GitHub 浏览全部 13 张全分辨率原图 **[`docs/images/comparisons/`](docs/images/comparisons/)**，或前往 **v1.4.0 Releases** 打包下载 **[`WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip`](https://github.com/ZefroseKingOfSpace/High-Performance-EOTF-Boost-Suite/releases/download/v1.4.0/WuWa_GlareBloom_Comparison_Screenshots_v1.4.0.zip)**（覆盖 **`0%` / `60%` / `100%` 游戏内全局泛光强度** 以及额外 HDR 辉光开关对比）。

![GlareBloom 对比游戏原版泛光 — 霓虹夜景（60% 与 100% 游戏泛光强度）](docs/images/05_glarebloom_vs_vanilla_neon_city.png)

![GlareBloom 对比游戏原版泛光 — 庭院光柱（60% 与 100% 游戏泛光强度）](docs/images/06_glarebloom_vs_vanilla_courtyard.png)

![可选额外 HDR 辉光叠加 — 关闭 vs 开启（大教堂与霓虹夜景）](docs/images/07_extra_hdr_glow_overlay.png)

---

## 实测环境与基本要求

- **作者实测配置：** **RTX 5070 Ti** + **技嘉 AORUS FO32U2P（`F06`，4K 240 Hz HDR10）**，运行 **《鸣潮》（4.0）** **4K**、**NVIDIA DLSS 帧生成 `3×`**（支持 `2×–6×` 多帧生成）、**[WuWa Enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)**（作者 `ItsTheSewerRat`）与 **RenoDX（Passthrough 直通模式）**。*（具体版本号与显示器 OSD 参数见下方技术详情。）*
- **社区反馈（未经作者实测）：** 有社区用户反馈 **RTX 5090 的 `sm86` DLSS-to-XeSS 帧插值插件** 可并行运行且暂未发现 Bug。除此之外的环境均未实测（`FO32U2P_EOTF_PreFG.addon64` 标注为 **实验性 / Experimental**）。
- **必须使用的 ReShade 版本：** 仅限 **ReShade `6.8.0`**。**切勿**升级到 `6.9.0+`，否则 RenoDX 菜单会消失。
- **仅限 FO32U2P（`F06`）（其他显示器提醒）：** 仅针对 **技嘉 AORUS FO32U2P（`F06`，`HDR Peak 1000`）** 调校。每台 OLED 显示器特性都不一样 —— 如果你用的是其他型号，需要**自行调整亮度曲线/参数，或让 AI 针对你的显示器型号生成一份专属配置**（配置文件位置见下方技术详情）。

---

## 我应该选哪个文件？（快速选择）

前往 **Releases** 下载 **`High-Performance-EOTF-Boost-Suite_Release.zip`**（所有文件平铺在根目录，无嵌套文件夹），然后按需求选择**一种**方案：

| 你的需求 | 复制的文件 | 放置位置 |
| :--- | :--- | :--- |
| **FO32U2P 亮度增强 + 鸣潮眩光附赠（鸣潮 + DLSS 帧生成推荐）** | `WuWa_GlareBloom_EOTF.addon64` | 放在 `Client\Binaries\Win64\` 下，与 `d3d12.dll` / `dxgi.dll` 同目录 |
| **独立 FO32U2P 亮度增强插件（实验性）** | `FO32U2P_EOTF_PreFG.addon64` | 放在无反作弊游戏的 ReShade 同目录*（鸣潮 + DLSS 帧生成之外未实测）* |
| **标准 ReShade `.fx` 着色器（不用插件）** | `EOTF_Boost_FO32U2P_F06_v3.fx` *（鸣潮可选配 `GlareBloom.fx`）* | `reshade-shaders\Shaders\` *（同时启用时请把 `GlareBloom` 排在 `EOTF_Boost` **之前**）* |
| **仅鸣潮眼部眩光（不含亮度增强 — 原始项目范围）** | `WuWa_GlareBloom.addon64` | 放在 `Client\Binaries\Win64\` 下，与 `d3d12.dll` / `dxgi.dll` 同目录 |

*（说明：`WuWa_GlareBloom_EOTF.addon64` 沿用最初的发布文件名，避免老用户升级时目录里同时残留两个冲突插件。）*

**快速安装提示：**
1. 安装 **ReShade `6.8.0`**（仅使用 `.addon64` 时才装插件支持版，并留意上方反作弊风险）。
2. **只放一个** `.addon64` 文件。从 `.fx` 换用插件时，请在 ReShade 列表里手动取消勾选 `.fx`，避免重复提亮两次。
3. **中英文一键切换：** 两款插件默认英文，菜单顶部自带语言切换按钮。
4. **速度与 HUD 选项（鸣潮插件）：** 在 **挂接时机** 里，**`自动（帧生成前）`** *（默认）*会在帧生成前同时增强画面、HUD 与菜单；**`HUD 之前（仅 3D 画面 — 最快）`** 速度最快，保持游戏内 HUD 不变亮，同时依然自动增强菜单和过场动画；**`强制标准模式（帧生成后）`** 是较慢的备用回退模式。

---

<details>
<summary><strong>详细功能与设置说明</strong></summary>

### 界面、设置与语言说明
- **统一亮度设置与 RenoDX 同步（鸣潮插件）：** 第 1 节（`1. 显示器亮度与 RenoDX 同步`）集中管理 `从 RenoDX 同步亮度等级`、EOTF 增强与额外辉光共用的单一 **`峰值亮度上限（尼特）`**、`游戏亮度 / 纸白亮度（尼特）`、仅用于校准的 `UI 前校准基准（尼特）`，以及关闭同步时显示的手动 `UI 前伽马曲线`（`sRGB` / `2.2` / `2.4`）。取消勾选同步后会立即把上次同步的 RenoDX 数值复制到手动滑块（无亮度跳变）并停止后台检查。
- **高光色彩保护开关：** `保护高光中的鲜艳色彩` 默认开启且为 `100%`，防止红色、火焰、霓虹特效在 Peak 1000 附近偏色发黄；若偏好更亮高光可随时调低或关闭。
- **高可靠快捷键与完整重置：** 两款插件均采用边沿追踪 `HotkeyEdgeTracker` 与点击即录的快捷键按钮，快速连按不再漏触发；点击 **重置所有设置为默认值** 会一并清空快捷键绑定。
- **中英文切换字体提示（仅限插件）：** 配置保存在 `ReShade.ini` 的 `[FO32U2P_UI] UILanguage` 中。中文系统会自动加载 `msyh.ttc`；英文系统若看到问号，请在 ReShade 的 **Settings -> User Interface -> Font** 中选择 `C:\Windows\Fonts\msyh.ttc`（微软雅黑）。*（独立 `.fx` 着色器保持英文，欢迎用户自行翻译。）*
- **多插件防冲突：** 同时放入两个 `.addon64` 时会自动避让，不会重复叠加。

### 1. FO32U2P (F06) 高性能 EOTF 亮度增强套件（核心功能）
- **`FO32U2P_EOTF_PreFG.addon64`** *（DX12 + DX11 — **实验性** 独立帧生成前插件）*
  - 独立版帧生成前 FO32U2P `F06` EOTF 亮度增强（`16` 个签名 `SM 6.0` DXIL 管线含 `8` 个色彩空间/模式特化通道 + `7` 个 `SM 5.0` DXBC 通道），内置加固 DX11 状态保存/恢复、`HDR 信号模式` 选择与 `IDXGIOutput6` 回退、Enhanced Barriers 安全回退、**English / 简体中文** 切换按钮与 **切换亮度增强快捷键**。详见 [addons/eotf_boost_standalone_experimental/README.md](addons/eotf_boost_standalone_experimental/README.md)。
- **`WuWa_GlareBloom_EOTF.addon64`** *（DX12 — 鸣潮眼部眩光 + 帧生成前 FO32U2P EOTF 一体化插件）*
  - 源码位于 [addons/eotf_boost_wuwa_unified/](addons/eotf_boost_wuwa_unified/README.md)。`Stage 3` EOTF 增强支持三种挂接时机（下拉顺序：默认**自动（帧生成前）**、最快**`HUD 之前（仅 3D 画面 — 最快）`**、回退**强制标准模式（帧生成后）**）：**HUD 之前**最快（每原生帧仅 1 次原地通道，在 HDR10 与 scRGB 下均保持游戏 HUD 不被增强，配合零过冲 `hudHardCut` 与精确线性 `2×2` `64×64` UI 后 HUD 亮度增量采样，自动区分 3D 场景内全息电视视频与全屏过场动画，主界面 `1/1` 代理环无闪烁，并自动增强全屏 2D 菜单与预渲染过场）；**自动（帧生成前）**为默认推荐（裁剪 UE4 UI 中途临时副本后，每原生帧仅 2 次零拷贝原地 UAV 通道，增强 3D + HUD + 菜单，未开帧生成时自动回退）；**强制标准模式**在帧生成后对每个显示帧运行。
  - **帧生成前引擎与计算全面加固（`v1.4.0`）：** 编译期特化 SM6.0 PQ/scRGB 计算管线（`Fast` 原地 DXIL 体积缩减 `-61.5%`）、`WaveActiveAnyTrue` 归约、纯黑与同值 UAV 写入跳过、跨队列零等待 Streamline 围栏安全（彻底消除快速开关亮度增强时的 WDDM 死锁）、共享 `shared/fo32u2p_prefg_engine.hpp` 状态机、零开销 **32 条回溯飞行记录器**、4 槽预设保存同步保护，以及支持 `HUD 之前` / `自动` / `强制标准`、`2×–6×` NVIDIA DLSS 多帧生成、外挂 `.fx` 链、`SaveBeforeShot` 与 `SaveOverlayShot` 的**零闪烁延迟干净帧 ReShade 截图**。
- **`shaders/EOTF_Boost_FO32U2P_F06_v3.fx`** *（独立 ReShade `.fx` 着色器）*
  - **单一显示器配置区块：** 20 锚点（`3%–100%` APL）单调 PCHIP 曲线与 `1000` 尼特默认上限（滑块最高 `4000` 尼特）集中于 `shared/fo32u2p_f06_eotf_core.hlsli` 顶部（以及 `shared/fo32u2p_eotf_runtime.hpp` 顶部对应默认值）。
  - **平滑主控倍率 & 临界阻尼时间追踪：** 闭环反馈严格限定在 `<= 1.0` 物理平衡区，超过 `1.0` 时在闭环外线性放大增益；`100 µs` 级真实时钟滚动直方图扫描（默认 `120` 次/秒）与硬切场景速度归零重置，在 `45–240 FPS` 下零漂移（`0.00%`）。
  - **纯黑位与 BT.2100 `ICtCp` 恒定色相高光保护：** 精确保色深暗部保护（默认 `1.50` 尼特）、亚 1 尼特 Vlachos 单 IGN TPDF 暗部安全 PQ 抖动、平滑超广色域 scRGB C0 连续性，确保 QD-OLED 纯黑始终为 `0.000` 尼特；默认开启 `100%` BT.2100 `ICtCp` 恒定色相高光保护（PQ 平均色相误差 `0.11°` / 最大 `0.18°`，色度保留 `0.999+`）。

### 2. 《鸣潮》GlareBloom 眼部眩光（原始项目范围 / 附赠功能）
*（专为《鸣潮》制作，因《鸣潮》泛光是本项目最初目标而保留在套件中。）*
- **`WuWa_GlareBloom.addon64`** *（DX12 — 仅含 GlareBloom，不编译任何 EOTF 代码）*
  - **Stage 1（色调映射前，零额外渲染通道）：** 原地将 UE4 `BloomCombinePS`（`0xA46C7647` + 旧版 `0x49CAEB7B` 回退）升级为校准的 **CIE 146:2002 / Stiles–Holladay** 双瓣眼部眩光曲线（`关闭 / 25% / 50% / 75% / 100%`，默认 `100%`，仅 `0.0310 ms` / `+0.0155 ms`）。
  - **Stage 2（色调映射后 / HUD 前 `FP16`，默认关闭）：** 可选预编译签名 SM6.0 5 级辉光计算金字塔（含 `6` 个 PQ/scRGB 特化管线与暗部 PQ TPDF 防色带抖动，关闭时占 `0` 显存），采用 `18×18` 共享内存线性解码 `2×2` 提取与恒亮度 CIE-`xy` Rec.2020 辉光色彩饱和度，严格注入在游戏 HUD 之前；**`跳过视频与过场动画（仅 3D 场景）` 默认开启**；默认峰值 `1000` 尼特、游戏纸白 `203` 尼特、手动阈值 `173` 尼特，支持快捷键开关。
  - **可选 RenoDX 预设同步：** 自动读取 `[renodx-preset1..3]` 并逐键回退至 `[renodx]`，支持 `ToneMapPeakNits`、`ToneMapGameNits`、`ToneMapUINits`、`SwapChainGammaCorrection` 与 `GammaCorrection`。
- **`shaders/GlareBloom.fx`** *（《鸣潮》独立 `.fx` 版本；加载顺序请在 `EOTF_Boost_FO32U2P_F06_v3.fx` **之前**）*
  - 5 级 CIE 146:2002 眼部眩光金字塔（`1/2` 至 `1/32`），支持线性 `2×2` 提取、恒亮度 CIE-`xy` 辉光色彩饱和度、暗部 PQ TPDF 抖动、自然眼部眩光衰减、战斗霓虹色彩漫溢、光追单像素闪烁过滤与高光过曝保护（默认 `0.92`，SDR BT.709 模式下自动锚定纸白亮度）。

</details>

<details>
<summary><strong>技术参数、RTX 5070 Ti 4K 实测耗时（ms）与源码编译</strong></summary>

### 实测软硬件版本与显示器 OSD 基准
- **实测版本栈：** RTX 5070 Ti + 技嘉 AORUS FO32U2P（`F06`，4K 240 Hz HDR10），《鸣潮》4.0（4K、DLSS 性能档 Preset M / DLSS-RR Preset F Transformer Gen 2、DLSS 帧生成 `3×` 最新 DLSS DLL），**WuWa Enhancer `v4.0.3.0`**，**RenoDX `v0.2026.1231.117`**（Passthrough 模式；亦完成 **`v0.2026.1227.938`**、**`v0.2026.1225.0438`**、**`v0.2026.1224.406`**、`v0.2026.1218.935`、`v0.2026.1213.2309` 实测/哈希验证），**ReShade `6.8.0`**（`API v20` / `Dear ImGui v1.92.5-docking` `19250`）。
- **FO32U2P（`F06`）OSD 基准：** `HDR Peak 1000`、`对比度 = 50`、`暗部 / 亮部 / 色彩增强 = 关闭`（默认峰值与面板参考白点为 `1000` 尼特，最高可调至 `4000` 尼特）。
- **其他 OLED 显示器自定义：** 所有显示器专属参数均集中于 `shared/fo32u2p_f06_eotf_core.hlsli` 顶部的单一 **Monitor Profile 区块**（以及 `shared/fo32u2p_eotf_runtime.hpp` 顶部对应默认值）。

### 4K (`3840×2160`) 离线 D3D12 测试台 GPU 耗时（RTX 5070 Ti，`v1.4.0` 硬件 `ID3D12QueryHeap` 平均 & `1%` 最差耗时 `ms`）
*（以无效果对照组 `Raw_NoEffect_1x = 0.000 ms` 为基准，全表 `ShotDiff = 0.000000`、`Blk0 = 0.000000` 尼特，`75/75` 项 D3D12+D3D11 回归门禁通过；实际游戏内表现取决于场景负载与驱动设置。）*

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
- `addons/eotf_boost_wuwa_unified/` — 主一体化 **FO32U2P EOTF 亮度增强 + 鸣潮眩光** 插件源码（编译生成 `WuWa_GlareBloom_EOTF.addon64` 及可选的纯眩光附赠版 `WuWa_GlareBloom.addon64`）。
- `addons/eotf_boost_standalone_experimental/` — 独立通用 **FO32U2P EOTF 亮度增强** 插件源码（DX12 + DX11，编译生成 `FO32U2P_EOTF_PreFG.addon64`）。
- `shared/` — 单一真源 FO32U2P EOTF HLSL/计算核心、显示器曲线表、帧生成前引擎、运行时、双语界面文本与 GlareBloom 核心。
- `shaders/` — 零 `#include` 独立 ReShade `.fx` 着色器（`EOTF_Boost_FO32U2P_F06_v3.fx`、`GlareBloom.fx`）及模板（`shaders/src/`）。
- `docs/images/` — README 性能图表（`01–04`）、《鸣潮》GlareBloom 实机对比图（`05–07`），以及全部 13 张全分辨率原始对比图（[`docs/images/comparisons/`](docs/images/comparisons/)）。

仅需 **Visual Studio 2022 / Build Tools**（C++ 桌面开发，x64 `cl.exe`）与 **Windows 10/11 SDK**（`dxc.exe`、`dxil.dll`、`fxc.exe`），无需 CMake 或 Python：
- 一键同步所有 `.fx` 着色器、编译签名 DXIL/DXBC 头文件并构建全部 3 个 `.addon64`：
  ```bat
  build.bat
  ```
- 检查源码、模板与编译产物是否零漂移：
  ```bat
  build.bat --check
  ```

</details>

---

## 致谢与上游来源

- **简体中文界面翻译：** **chain_wAw (with DeepSeek)**
- **FO32U2P EOTF / QD-OLED ABL 补偿算法源流（MIT）：**
  - 原始着色器：[DespairArdor/QD-OLED-APL-FIXER](https://github.com/DespairArdor/QD-OLED-APL-FIXER)
  - 参考上游分支：[mspeedo/QD-OLED-APL-FIXER](https://github.com/mspeedo/QD-OLED-APL-FIXER) 与 [shansolox/QD-OLED-APL-FIXER](https://github.com/shansolox/QD-OLED-APL-FIXER)
- **光学测量参考数据：** [RTINGS](https://www.rtings.com/)（Test Bench 2.1.2 技嘉 AORUS FO32U2P `HDR Peak 1000` 亮度数据）
- **RenoDX 与鸣潮 HDR 模组：** `shortfuse`（[clshortfuse/renodx](https://github.com/clshortfuse/renodx)）、`wuwano` 与 `spiwar`
- **WuWa Enhancer：** `ItsTheSewerRat`（[ItsTheSewerRat/rats-enhancer](https://github.com/ItsTheSewerRat/rats-enhancer)）
- **ReShade SDK 与 Dear ImGui：** `crosire`（[crosire/reshade](https://github.com/crosire/reshade)）、Omar Cornut（[ocornut/imgui](https://github.com/ocornut/imgui)）
- **开发与调校：** 由非程序员作者主导方向与实机 HDR 测试，借助 **Google Antigravity** 协助开发。
