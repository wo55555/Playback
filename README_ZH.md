<div align="center">
  <img src="assets/pack_icon.png" alt="Playback 图标" width="160">
  <h1>Playback</h1>
  <p><strong>录下此刻，再现世界。</strong></p>
  <p>面向 Windows x64 LeviLamina 与实验性 Android ARM64（PreLoader / LeviLauncher）的开源 Minecraft 基岩版回放录制与电影相机编辑模组，并在两个平台上提供实验性视频导出。</p>

  <p>
    <img src="https://img.shields.io/badge/release-v0.5.0-4c8bf5?style=flat-square" alt="Playback v0.5.0">
    <img src="https://img.shields.io/badge/Minecraft%20Bedrock-Windows%20x64-62b47a?style=flat-square" alt="Windows x64 Minecraft 基岩版">
    <img src="https://img.shields.io/badge/Android%20ARM64-%E5%AE%9E%E9%AA%8C%E6%80%A7-e69f00?style=flat-square" alt="Android ARM64 实验性">
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=flat-square" alt="AGPL-3.0 许可证"></a>
  </p>

  <p>
    <a href="docs/getting-started.zh-CN.md">开始使用</a>
    ·
    <a href="#模组兼容性与-sdk">模组 SDK</a>
    ·
    <a href="https://github.com/wo55555/Playback/releases">发行版本</a>
    ·
    <a href="CHANGELOG.md">更新日志</a>
    ·
    <a href="https://github.com/wo55555/Playback/issues">问题反馈</a>
    ·
    <a href="CONTRIBUTING.md">参与贡献</a>
    ·
    <a href="#行为准则">行为准则</a>
    ·
    <a href="README.md">English</a>
  </p>

  <p>
    <a href="https://discord.gg/qKrT38mFh7"><img src="https://img.shields.io/discord/1531092797367652403?style=for-the-badge&amp;logo=discord" alt="Playback Discord 在线人数"></a>
    <a href="https://qm.qq.com/q/ufJatMDcha"><img src="https://img.shields.io/badge/QQ-%E5%8A%A0%E5%85%A5%E7%BE%A4%E8%81%8A-EA0000?style=for-the-badge&amp;logo=qq&amp;logoColor=white" alt="加入 Playback QQ 群"></a>
  </p>
</div>

> [!WARNING]
> Playback 目前仍处于早期开发阶段，现有公开版本均为预发布版本。请备份重要世界和录制文件；在 Minecraft、LeviLamina、PreLoader 或 Playback 版本发生变化后，不保证旧回放仍然兼容。

Playback 将客户端可见的 Minecraft 基岩版游戏过程录制为便携回放文件，在隔离的本地回放世界中重建场景，并提供基于时间线的电影相机关键帧。两个平台均提供实验性的多格式视频与 PNG 序列导出。

## 快速开始

> [!IMPORTANT]
> 建议尽量使用干净的 LeviLamina（Windows）或 LeviLauncher / PreLoader（Android）实例；目前不保证与其他模组广泛兼容。

### Windows x64（LeviLamina）

1. 为目标 Minecraft 版本创建或选择干净的 LeviLamina 客户端实例。
2. 通过 LeviLauncher/Lip 安装匹配的 Playback 变体（例如 `lip install github.com/wo55555/Playback@0.5.0#client_mc26_20`），或从 Release 解压对应的 `Playback-mc<ver>-windows-x64.zip`。
3. 启动游戏，使用 `record start` / `record pause` / `record stop`（或暂停菜单中的录制按钮）进行录制，然后从主菜单的 **Playback** 浏览器打开导出的回放。

### Android ARM64（实验性，LeviLauncher / PreLoader）

1. 在 LeviLauncher 中安装受支持的 Minecraft 基岩版 `arm64-v8a`（`1.26.1x`–`1.26.6x`）实例并启用 PreLoader。
2. 将通用的 `playback-android-0.5.0-arm64-v8a.levipack` 作为原生预加载模组导入。
3. 启动游戏后，通过悬浮胶囊或主菜单的 **Playback** 入口进行录制、浏览回放，并在触控优先的工作区中编辑相机。

截图、完整 Lip 命令、手动安装、Android 触控操作以及录制回放说明见[安装与使用指南](docs/getting-started.zh-CN.md)。

## 运行展示

### Windows x64

<p align="center">
  <strong>主菜单入口</strong><br>
  <img src="docs/images/showcase/zh-cn/main-menu.webp" alt="Minecraft 主菜单中的 Playback 入口" width="900">
</p>

<p align="center">
  <strong>原生回放浏览器</strong><br>
  <img src="docs/images/showcase/zh-cn/replay-browser.webp" alt="Playback 回放浏览器" width="900">
</p>

<p align="center">
  <strong>回放预览与文件详情</strong><br>
  <img src="docs/images/showcase/zh-cn/replay-details.webp" alt="Playback 回放预览、元数据和文件操作" width="900">
</p>

<p align="center">
  <strong>游戏内时间线编辑器</strong><br>
  <img src="docs/images/showcase/zh-cn/timeline-editor.webp" alt="Playback 游戏内时间线编辑器" width="900">
</p>

### Android ARM64（实验性）

<p align="center">
  <strong>触控回放浏览器</strong><br>
  <img src="docs/images/showcase/android/zh-cn/replay-browser.webp" alt="Playback Android 回放浏览器" width="900">
</p>

<p align="center">
  <strong>触控优先时间线编辑器</strong><br>
  <img src="docs/images/showcase/android/zh-cn/timeline-editor.webp" alt="Playback Android 时间线编辑器" width="900">
</p>

<p align="center">
  <strong>导出页</strong><br>
  <img src="docs/images/showcase/android/zh-cn/export-page.webp" alt="Playback Android 视频导出页" width="900">
</p>

> [!NOTE]
> 目前的 UI 仍在积极开发中，当前 UI 界面不代表最终效果。

## Minecraft 基岩版回放与相机功能

- **录制与归档** — 异步捕获区块（含多人传输模式）、实体、方块实体、玩家状态、时间与缩略图，输出便携回放文件。
- **自定义方块与维度** — 注册服务器自定义方块并按名称解析自定义维度，还原模组世界。
- **回放浏览器与回放** — 在主菜单浏览器（平铺/列表、搜索、导入、筛选、排序、重命名、删除）中打开隔离本地回放世界。
- **时间线编辑器** — 支持播放/暂停/跳转/倍速、可缩放轨道、可调面板、相机/序列/实体片段编辑、撤销/重做与工程持久化。
- **电影相机关键帧** — 记录位置、偏航、俯仰、滚转与 FOV，支持平滑、线性、缓入缓出、保持、Hermite 与三次贝塞尔插值，并在维度变化处自动切断。
- **第一人称跟随** — 以录制者、玩家或实体视角还原 HUD、手持地图、视角摇晃及传送门/睡觉效果（跟随录制者时可预览容器与表单）。
- **世界与渲染过滤** — 支持按实体显隐、类别与粒子过滤、构图辅助线，以及原版渲染器纯色天空/透明背景导出。
- **预览控制** — 独立控制 HUD、名称标签、预览音量、静音与暂停静音，不影响导出音频。
- **视频导出（Windows 与 Android）** — 内置进程内 FFmpeg 8.1.2（Android 集成 `x264`、`libvpx`、`MediaCodec`；Windows 支持硬件编码），提供预设、暂停/继续、MP4/MKV/MOV/WebM/GIF/PNG 序列、H.264/H.265/AV1/VP9/ProRes、AAC/Opus/FLAC 或附属 WAV、自定义分辨率、预热帧与额外渲染。
- **Windows D3D 采集** — 支持原生 D3D12（1x/2x/4x SSAA）与 D3D11（1x）。
- **Android ARM64（实验性）** — 通用 `.levipack`（运行时符号适配 `1.26.1x`–`1.26.6x`），配备触控优先界面、安全区顶栏、悬浮胶囊、可拖拽时间轴抽屉及虚拟摇杆/旋转触控板。
- **双语与模组 SDK** — 英文/简体中文界面，并提供零依赖 V1 C ABI 与纯头文件 C++20 [playback-sdk](https://github.com/wo55555/playback-sdk)。

## 本版更新

`v0.5.0` 将 Windows x64 和实验性 Android ARM64 版本合并发布。在 Android 上，你可以通过悬浮胶囊开始录制，拖动时间线浏览回放，用虚拟摇杆和旋转触控板取景，并直接在设备上导出视频和音频。

> [!CAUTION]
> Playback 仍为预发布版本，可能进行不兼容的格式或配置更新。早于 `v0.4.0` 的录像不再支持，必须重新录制；程序可能无法识别旧归档的不兼容性。相机切换轨道已移除，旧编辑器工程中的切换轨道数据会被丢弃。升级前请备份录像和工程，不提供迁移功能。

> [!IMPORTANT]
> 主菜单中的 **Playback** 按钮仍依赖轻量 UI 资源包。通过 Lip 或完整 Release ZIP 安装时，资源包会放入 `mods/playback/resource_packs/playback-ui/`；Release 同时提供 `playback-ui.mcpack` 供单独手动导入。

完整发行历史与详细变更见[更新日志](CHANGELOG.md)。

## 兼容性

### Windows x64（LeviLamina）

`v0.5.0` 标签下提供五个 Windows ZIP、`playback-ui.mcpack` 和通用 Android `.levipack`。请根据 Minecraft 与 LeviLamina 版本选择对应的 Windows 变体。

| 目标 ID | Minecraft / LeviLamina | Lip 变体 | Windows ZIP 产物 | 状态 |
| --- | --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `Playback-mc26.10-windows-x64.zip` | 预发布 |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `Playback-mc26.20-windows-x64.zip` | 预发布 |
| `win-x64-26.40` | `26.40.*`（`>=26.40.5 <26.41.0`） | `client_mc26_40` | `Playback-mc26.40-windows-x64.zip` | 预发布 |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `Playback-mc26.50-windows-x64.zip` | 预发布 |
| `win-x64-26.60` | `26.60.*`（`1.26.60.5` 需 `>=26.60.12 <26.61.0`） | `client_mc26_60` | `Playback-mc26.60-windows-x64.zip` | 预发布 |

所有 Windows 目标均作为 Windows x64 上的 LeviLamina 纯客户端模组运行。`win-x64-26.50`（`client_mc26_50`）对应 Minecraft 26.51；`win-x64-26.60`（`client_mc26_60`）严格要求 Minecraft `1.26.60.5` 与 LeviLamina `>=26.60.12 <26.61.0`，不支持其他 26.60 游戏构建；26.40 的依赖范围为 `>=26.40.5 <26.41.0`。

### Android ARM64（实验性）

| 发行包 | ABI / 加载器 | 支持的 Android Minecraft 基岩版 | 状态 |
| --- | --- | --- | --- |
| `playback-android-0.5.0-arm64-v8a.levipack` | `arm64-v8a` · LeviLauncher / PreLoader（`preload-native`） | `1.26.1x` 至 `1.26.6x`（`1.26.10`–`1.26.66`） | 实验性 |

Android 发行包为单一通用二进制，通过运行时符号解析跨 `1.26.1x`–`1.26.6x` 生效。

> [!NOTE]
> MC 26.20 有意跳过 `0.2.0` 版本。该运行时上的视频导出无法工作：26.20 头文件错误声明了结构体对齐，导致采集路径从填充字节读取渲染项数量，把所有提交都判定为纯覆盖层，每次导出都卡在第 0 帧。因此 26.20 发行线从 `v0.1.2-mc26.20` 直接进入包含该修复的 `v0.2.1-mc26.20`。MC 26.10 发行线不受影响，已正常发布 `v0.2.0-mc26.10`。

> [!TIP]
> Playback 为纯客户端模组，支持在本地世界和多人服务器中录制游戏过程。

## 模组兼容性与 SDK

自 `v0.4.3` 起，Playback 导出了稳定、零依赖的 V1 C ABI（`playback_acquire_api(1)`），并配套提供基于 MIT 协议的纯头文件 C++20 SDK：**[wo55555/playback-sdk](https://github.com/wo55555/playback-sdk)**（`v1.0.0-alpha.1`）。第三方 LeviLamina 客户端模组无需链接 Playback 即可集成；当玩家未安装 Playback 时，所有 SDK 调用都会自动安全退化为空操作。

- **运行时策略门控（无需注册通道）** — 无锁查询录制、回放、预览、导出、跳转追赶、HUD 显隐、输入/相机让权以及当前观察实体（`shouldRenderModHud()`、`shouldPlayEffects()`、`allowsPlayerInput()`、`allowsCameraControl()`、`viewActorId()`）。
- **时间轴时钟与会话生命周期** — 使用 `TimelineClock` 替代真实墙钟驱动动画、弹簧物理与粒子发射器，确保慢放、暂停、跳转和离线导出下依然平滑，并通过 `observeSession()` 响应回放、跳转和导出切换事件。
- **纯客户端自定义状态与事件** — 使用声明式 `Schema<T>`、`LocalVar<T>` / `ActorVar<T>` / `GlobalVar<T>`、`Effect<T>` 与子 tick 帧间插值（或直接使用 `StateChannel<T>` / `EventChannel<T>`）将纯客户端数据原生写入回放归档；同时提供跨线程快照桥接 `RenderMirror<T>` 与离线单元测试桩 `FakePlayback`。

### 快速接入

- **单头文件引入**：直接将 [`dist/playback_sdk.hpp`](https://github.com/wo55555/playback-sdk/blob/main/dist/playback_sdk.hpp) 复制到模组源码目录（或从 [playback-sdk Releases](https://github.com/wo55555/playback-sdk/releases/tag/v1.0.0-alpha.1) 下载）。
- **xmake 包依赖**：添加 `add_repositories("playback-sdk https://github.com/wo55555/playback-sdk")` 与 `add_requires("playback-sdk 1.0.0-alpha.1")`。
- **可选依赖声明**：在模组的 `manifest.json` 中声明 `"optionalDependencies": [{ "name": "playback" }]`，保证安装了 Playback 时它先于你的模组加载。
- **C / FFI 调用**：使用 [`include/playback/sdk/abi.h`](https://github.com/wo55555/playback-sdk/blob/main/include/playback/sdk/abi.h)（与本仓库中的 `include/playback/CompatApi.h` 完全一致）。
- **文档入口**：[专题学习中心](https://github.com/wo55555/playback-sdk/blob/main/docs/guides/README.zh-CN.md) · [分步教程](https://github.com/wo55555/playback-sdk/blob/main/docs/tutorial.zh-CN.md) · [集成指南](https://github.com/wo55555/playback-sdk/blob/main/docs/integration.zh-CN.md) · [C ABI 参考](https://github.com/wo55555/playback-sdk/blob/main/docs/abi.zh-CN.md)

## 从源码构建

Windows x64 目标由单一代码库通过 xmake（配合 `targets/matrix.json` 指定的 Visual Studio MSVC 或 LLVM `clang-cl`）构建，实验性通用 Android ARM64 包通过 CMake 与 Android NDK 构建。目标选择、构建命令、输出结构和依赖排错见[源码构建指南](docs/building.zh-CN.md)。

## 命令

| 命令                        | 说明                                                 |
| --------------------------- | ---------------------------------------------------- |
| `playback version`          | 显示当前加载的 Playback 版本。                       |
| `record start`              | 开始或继续录制当前世界。                             |
| `record pause`              | 暂停当前录制。                                       |
| `record stop`               | 停止录制并导出回放。                                 |
| `record rate [20-120]`      | 查看或设置本地玩家视角每秒采样次数，重启游戏前有效。 |
| `record indicator [top_right\|top_left\|hidden\|on\|off]` | 设置录制指示器的显示位置或切换显隐状态。             |

## 语言

Playback 目前提供英文（`en_US`）和简体中文（`zh_CN`）翻译，翻译文件位于 `src/lang/`。

## 常见问题

### Playback 是什么？

Playback 是面向 Windows x64（LeviLamina）与实验性 Android ARM64（PreLoader / LeviLauncher）的 Minecraft 基岩版回放录制与相机编辑模组。它会保存客户端可见的会话数据，并在独立的本地回放世界中重建。

### Playback 可以录制多人服务器吗？

可以。Playback 是纯客户端模组，可录制本地世界或多人会话中客户端实际看到的区块、实体和经过筛选的数据包。2026 年 8 月 20 日热更新改进了采用其他区块传输方式或自定义实体注册表的服务器录制；修复前从未保存的数据无法恢复，受影响的回放可能需要重新录制。

### Playback 可以将回放导出为视频吗？

可以，两个平台均通过内置的进程内 FFmpeg 8.1.2 支持实验性离线视频导出。“导出”页支持 MP4、MKV、MOV、WebM、GIF 与 PNG 序列，视频编码支持 H.264、H.265、AV1、VP9 与 ProRes（依平台与容器支持情况而定；Windows 支持 NVIDIA、AMD、Intel 或 Media Foundation 硬件编码，Android 静态链接 `x264`、`libvpx` 与 `MediaCodec`），音频可选单声道或立体声的 AAC、Opus 或 FLAC（GIF 与 PNG 序列使用附属 `.audio.wav`），并支持自定义分辨率与 SSAA。在原版渲染器下支持通过 PNG 序列、ProRes 4444（MOV/MKV）或 VP9（WebM）保留透明背景。预览音量和静音不影响导出。

### 相机关键帧会跨维度插值吗？

不会。每次已录制的维度变化都会切断相机时间线，即使经过的中间维度没有相机关键帧也一样。

### 应该安装哪个 Playback 版本？

请按[兼容性](#兼容性)表选择。在 Windows 上请选择与当前 Minecraft 和 LeviLamina 版本匹配的目标（`26.51.*` 对应 `win-x64-26.50` / `client_mc26_50` / `Playback-mc26.50-windows-x64.zip`，`win-x64-26.60` / `client_mc26_60` 仅支持 Minecraft `1.26.60.5` 与 LeviLamina `>=26.60.12 <26.61.0`）。在 Android ARM64 上，为 `1.26.1x`–`1.26.6x` 安装同一个通用的 `playback-android-0.5.0-arm64-v8a.levipack` 即可。

## 开发状态与计划

- 录制、回放、相机、触控优先界面和导出工作流仍在持续构建与优化中。
- 后续将重点调试多人服务器会话的录制与回放，欢迎测试并反馈问题。
- 后续计划包括更广泛的渲染器与 Android 版本兼容，以及更多相机工具。

> [!TIP]
> **测试重点：** 报告相机、跨维度、区块加载、Android 触控或运行时问题以及导出问题时，请附上回放文件、日志、GPU、渲染后端和导出设置。

## 已知限制

- 回放格式仍在开发中，Alpha 版本之间可能发生变化。
- Playback 重建的是已录制的客户端可见状态，并不是原始服务器模拟过程的确定性副本。
- 当前不会将待处理的计划刻以及村庄、袭击、POI 等服务端系统保存为权威模拟状态。
- 视频导出仍为实验性功能，可能仍存在运行时问题。
- 日常录制、回放和导出建议使用原版标准／精美画质。光线追踪与灵动视效（Vibrant Visuals）已进行针对性的导出测试和计时修复，但仍属实验性路径，不代表已保证广泛的渲染器或着色器包兼容性。
- 纯色天空与透明背景导出要求使用原版渲染器、位于主世界，且镜头不在水或熔岩中。
- 部分导出的规则网格／抖动图案，以及偶发的原生维度加载警告仍在调查中。遇到问题请附上渲染器、导出设置、日志和可复现的短片段。
- D3D12 的 SSAA 上限为 4x（超采样渲染尺寸放不下时更低），D3D11 使用 1x。
- 相机只能渲染回放数据中实际存在的区块，无法重建从未录制的地形。
- 2026 年 8 月 20 日的修复无法追溯恢复现有回放归档中已经缺失的服务器区块或自定义实体注册数据。
- Minecraft、LeviLamina 或 PreLoader 更新后，需要重新确认兼容性。

报告可复现问题时，请尽量附带日志、相关版本和最小回放文件。

如需报告可复现问题，请[创建 Issue](https://github.com/wo55555/Playback/issues)。

## 参与贡献

构建说明见[源码构建指南](docs/building.zh-CN.md)，格式化和 Pull Request 流程见 [CONTRIBUTING.md](CONTRIBUTING.md)。

请阅读并遵守 [行为准则](CODE_OF_CONDUCT.md)。参与本项目即表示你同意遵守其中条款。

安全问题请按照 [SECURITY.md](SECURITY.md) 私下报告，不要为安全漏洞创建公开 Issue。

## 行为准则

Playback 采用 Contributor Covenant 行为准则。请在参与 Issue、Pull Request、Discussion 或社区空间之前阅读 [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)。

## 致谢

特别感谢 [LeviLamina](https://github.com/LiteLDev/LeviLamina) 的维护者与社区提供原生模组开发平台和工具，使 Playback 得以实现；同时感谢 [Flashback](https://github.com/Moulberry/Flashback) 项目及其贡献者，其回放理念与架构为 Playback 提供了重要启发。

## 许可证

Copyright (C) 2026 [wo555](https://github.com/wo55555)

Playback 采用 [GNU Affero 通用公共许可证 v3.0](LICENSE) 发布。分发修改版本时必须继续使用 AGPL-3.0，并提供对应源代码。第三方组件保留各自许可证，详情见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 和 `licenses/` 目录。
