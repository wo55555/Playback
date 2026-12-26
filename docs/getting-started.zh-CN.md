# Playback 安装与使用

[返回主文档](../README_ZH.md) | [English](getting-started.md)

## 安装前须知

Playback 同时支持 **Windows x64**（LeviLamina 客户端模组）与 **Android ARM64（实验性）**（PreLoader / LeviLauncher 原生预加载模组）。

### Windows x64（LeviLamina）

`v0.5.0` 标签下提供五个 Windows ZIP、`playback-ui.mcpack` 和通用 Android `.levipack`。请根据 Minecraft 与 LeviLamina 版本选择对应的 Windows 变体。

| 目标 ID | Minecraft / LeviLamina | Lip 变体 | Windows ZIP 产物 |
| --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `Playback-mc26.10-windows-x64.zip` |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `Playback-mc26.20-windows-x64.zip` |
| `win-x64-26.40` | `26.40.*`（`>=26.40.5 <26.41.0`） | `client_mc26_40` | `Playback-mc26.40-windows-x64.zip` |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `Playback-mc26.50-windows-x64.zip` |
| `win-x64-26.60` | `26.60.*`（`1.26.60.5` 需 `>=26.60.12 <26.61.0`） | `client_mc26_60` | `Playback-mc26.60-windows-x64.zip` |

上表五个目标均为预发布版本，请仅安装与当前实例匹配的变体。`win-x64-26.50`（`client_mc26_50`）对应 Minecraft 26.51；`win-x64-26.60`（`client_mc26_60`）要求 Minecraft `1.26.60.5` 与 LeviLamina `>=26.60.12 <26.61.0`；26.40 的依赖范围为 `>=26.40.5 <26.41.0`。

### Android ARM64（实验性）

| 发行包 | ABI / 加载器 | 支持的 Android Minecraft 基岩版 |
| --- | --- | --- |
| `playback-android-0.5.0-arm64-v8a.levipack` | `arm64-v8a` · LeviLauncher / PreLoader（`preload-native`） | `1.26.1x` 至 `1.26.6x`（`1.26.10`–`1.26.66`） |

> [!IMPORTANT]
> 建议尽量使用未安装其他第三方模组的独立 LeviLamina（Windows）或 LeviLauncher / PreLoader（Android）实例。目前暂不保证与其他模组广泛兼容。

> [!WARNING]
> 日常使用建议选择原版标准／精美画质。光线追踪与灵动视效（Vibrant Visuals）已进行针对性的导出测试，但仍属实验性路径。部分导出的规则网格／抖动图案，以及偶发的原生维度加载警告仍在调查中。

> [!CAUTION]
> `v0.5.0` 在各目标平台上仍是预发布版本。早于 `v0.4.0` 的录像不再支持，必须重新录制；程序可能无法识别旧归档的不兼容性。相机切换轨道已移除，旧编辑器工程中的切换轨道数据会被丢弃。升级前请备份录像和工程，不提供迁移功能。

## Windows 下使用 LeviLauncher 和 Lip 安装

以下截图以 `26.10` 实例为例，仅作安装流程示意，可能展示较早的界面布局。使用 `26.20`、`26.40`、`26.51` 或 `26.60` 时，请选择相互匹配的 Minecraft、LeviLamina 和 Playback 变体。

1. 在左侧边栏选择 **Download（下载）**，找到需要的 Minecraft 版本，通过安装菜单创建使用 **LeviLamina** 加载器的实例。

<p align="center">
  <img src="images/quick-start/zh-cn/install-instance.webp" alt="打开 Download 页面并安装使用 LeviLamina 的 Minecraft 实例" width="900">
</p>

2. 选择 **Instances（实例）**，打开新实例的设置，在**加载器**页面确认已经安装对应版本的 LeviLamina。

<p align="center">
  <img src="images/quick-start/zh-cn/verify-levilamina.webp" alt="打开 Instances 页面并确认实例已经安装 LeviLamina 加载器" width="900">
</p>

3. 选择 **Launch（启动）**返回主页面，选中目标实例，然后在**内容下载**区域选择 **lip**。

<p align="center">
  <img src="images/quick-start/zh-cn/open-lip.webp" alt="打开 Launch 主页面并在内容下载中选择 lip" width="900">
</p>

4. 搜索 **Playback**，然后打开由 `wo55555` 发布的软件包。

<p align="center">
  <img src="images/quick-start/zh-cn/search-playback.webp" alt="在 lip 中搜索 Playback" width="900">
</p>

5. 手动选择 **LL 依赖**和**游戏版本**与当前实例一致的发行版本与变体（`client_mc26_10`、`client_mc26_20`、`client_mc26_40`、`client_mc26_50` 或 `client_mc26_60`），然后点击该行中的**安装**。Lip 不会根据已安装的 LeviLamina 版本自动选择 Playback 变体。

<p align="center">
  <img src="images/quick-start/zh-cn/install-playback.webp" alt="通过 lip 安装兼容的 Playback 版本" width="900">
</p>

安装完成后启动或重启游戏，内置按钮资源包会自动加载，Minecraft 主菜单中应显示 **Playback** 按钮。Release 同时提供 `playback-ui.mcpack` 供单独手动导入。

## Windows 下使用 Lip 命令行安装

多变体 `lip.toml`（format 4）提供 `#client_mc26_10` 至 `#client_mc26_60` 五个 Windows 变体标签（其中 `26.60` 依赖不带 `#client` 的裸 `LeviLamina`）以及默认的 `android-arm64` `mcmod` 变体。请在目标 LeviLamina 实例的根目录中执行对应命令：

```powershell
# Minecraft / LeviLamina 26.10
lip install github.com/wo55555/Playback@0.5.0#client_mc26_10

# Minecraft / LeviLamina 26.20
lip install github.com/wo55555/Playback@0.5.0#client_mc26_20

# Minecraft / LeviLamina 26.40
lip install github.com/wo55555/Playback@0.5.0#client_mc26_40

# Minecraft / LeviLamina 26.51
lip install github.com/wo55555/Playback@0.5.0#client_mc26_50

# Minecraft 1.26.60.5 / LeviLamina >=26.60.12 <26.61.0
lip install github.com/wo55555/Playback@0.5.0#client_mc26_60
```

> [!NOTE]
> 多变体安装时必须保留末尾匹配的 `#client_mc26_<ver>` 变体后缀。请始终明确指定并核对匹配的目标；Lip 不会根据已安装的 LeviLamina 版本自动选择变体。

## Windows 手动安装

从 [Releases](https://github.com/wo55555/Playback/releases) 下载对应的 `Playback-mc<ver>-windows-x64.zip`（例如 `Playback-mc26.20-windows-x64.zip`），将压缩包内的 `playback` 目录解压到 LeviLamina 实例的 `mods` 目录，然后重启客户端。

## Android 安装与触控编辑器（实验性）

Playback 发布了单一通用 Android ARM64 安装包 `playback-android-0.5.0-arm64-v8a.levipack`，作为 **LeviLauncher / PreLoader** 的 `preload-native` 原生模组运行，并通过运行时符号解析兼容 Android Minecraft 基岩版 `1.26.1x` 至 `1.26.6x`（`1.26.10`–`1.26.66`）。

1. 在 **LeviLauncher** 中准备一个已启用 **PreLoader** 的 Minecraft 基岩版 `arm64-v8a`（`1.26.1x`–`1.26.6x`）实例。
2. 从 [Releases](https://github.com/wo55555/Playback/releases) 下载 `playback-android-0.5.0-arm64-v8a.levipack`，并在 LeviLauncher 中作为原生模组包导入（也可通过 `lip.toml` 安装默认的 `android-arm64` `mcmod` 变体 `Playback-client-android-arm64.mcmod`）。
3. 启动游戏后，Playback 提供以下触控工作流：
   - **悬浮启动胶囊** — 可折叠、可拖拽的悬浮胶囊界面，可在未打开菜单时一键开始、暂停或停止录制，并快速打开回放浏览器。
   - **原生回放浏览器** — 直接在主菜单或悬浮胶囊中浏览、导入、重命名、删除并打开 `.playback` 回放文件。
   - **触控优先紧凑工作区** — 适配安全区刘海/挖孔的顶部栏、可拖拽三段式底部时间轴抽屉（收起时保留迷你进度条）、带横向页签（**属性**、**世界**、**导出**、**设置**）的侧滑检查器，以及快捷操作栏。
   - **触控相机控制** — 在视口上滑动即可转动视角，点击顶栏**飞行**按钮可使用游戏原生移动与视角控制，或在**设置**中开启内置虚拟摇杆及第三人称**旋转视角**触控板。
   - **系统返回键逐层关闭** — 按下 Android 系统返回键时，会先关闭打开的浮层并清除选择；在 2.0 秒内双击返回键可退出回放，直接返回主菜单并重新打开回放浏览器。

> [!NOTE]
> Android 版除支持录制、回放播放以及触控优先的相机与时间线编辑外，同样支持进程内离线视频与音频导出。

## 录制

进入世界后，打开客户端命令控制台（或使用暂停菜单／悬浮胶囊中的录制按钮），运行：

```text
record start
record pause
record stop
```

`record start` 开始或继续录制，`record pause` 暂停录制，`record stop` 结束录制并导出回放。暂停菜单的小图标行也提供开始、暂停、结束和取消按钮；从暂停菜单结束录制时会要求输入回放名称。导出的回放归档位于 Playback 的 `data/replays` 目录。

`record indicator` 切换录制指示器的显示状态，`record indicator top_right|top_left|hidden|on|off` 设置持久化的显示位置或显隐状态。`record rate [20-120]` 设置本地玩家视角每秒采样次数，重启游戏前有效；初始值来自配置中的 `record.localPlayerUpdatesPerSecond`。

## 回放

1. 返回主菜单并选择 **Playback**（或在 Android 上从悬浮胶囊进入）。
2. 在回放浏览器中选择 `.playback` 或兼容的 `.zip` 回放文件。
3. 等待隔离回放世界和初始区块加载完成。
4. 使用时间线播放、暂停、跳转、调整倍速或跳至两端；使用 **File > Exit Replay**（或紧凑顶栏的**退出**）离开回放。退出后将直接返回主菜单（`start_screen`，跳过旧版游玩菜单与 OreUI 世界列表）并自动重新打开回放浏览器。

## 相机编辑

1. 在时间线编辑器中添加或选择相机。
2. 将播放头移动到目标 tick，使用**在播放头添加关键帧**。
3. 在**属性**检查器页中编辑位置、偏航、俯仰、滚转、FOV、插值模式和三次贝塞尔控制点。
4. 添加更多关键帧，播放或拖动播放头预览相机运动。暂停时关键帧也会更新预览；在桌面端视口上按住鼠标左键可移动自由相机（触控设备可使用触控拖拽、**飞行**模式或内置虚拟摇杆）。

每次已录制的维度变化都会自动切断相机插值。不同维度片段中的关键帧不会相互连接，即使中间维度没有相机关键帧也一样。

第一人称与第三人称轨道在首尾关键帧之间观看指定的录制玩家；轨道重叠时，列表中更靠上的轨道优先。视口的对象选择器和右键菜单（或“世界”页的实体列表）也可跟随玩家或实体。桌面端跟随玩家时按 `F5` 切换第一／第三人称，单独轻按 `Shift` 可停止跟随。

在预览工具栏中还可以切换**构图线**（三分线、中心十字、安全框），用于辅助取景构图；构图线仅显示在预览视口中，不会写入导出画面。

## 世界与预览选项

检查器的**世界**页统一管理同时作用于预览和导出的场景选项，以及仅作用于预览的音频控制：

- **实体显隐与渲染过滤** — 搜索玩家与实体、单独隐藏或显示指定实体、将相机移至实体旁，或按类别开关渲染过滤（玩家、旁观者、敌对/友好生物、掉落物、经验球、弹射物、其他实体、粒子）。隐藏列表与渲染过滤随工程保存、支持撤销/重做，并对预览和导出同时生效。
- **世界环境** — 在未启用昼夜时间轨道／天气轨道时覆盖场景时间或天气；**天空**支持在**原版**与**纯色**（绿、蓝、品红、黑、白或自定义颜色）之间切换，便于在原版渲染器（主世界且镜头不在水/熔岩中）下进行抠像预览与导出。
- **HUD 与名称标签** — 选择显示的 HUD 元素（聊天栏、Boss 栏、标题文字、计分板、动作栏、快捷栏，默认仅开启快捷栏），并独立开关**玩家名称标签**与**生物名称标签**。HUD 元素开关同时作用于预览和导出（除非导出时勾选“隐藏 HUD”隐藏整个 HUD）；名称标签开关同样作用于预览与导出，且不受“隐藏 HUD”影响。已录制的容器与服务器表单仅在第一人称跟随录制者时预览。
- **预览音频** — 预览的**静音**、**音量**和**暂停时静音**随编辑器布局保存，不改变导出音频。**暂停时静音**默认开启，抑制暂停或跳转期间触发的世界音效。

## 快捷键

桌面端编辑器中的**帮助 > 快捷键**会列出当前绑定。

| 快捷键                          | 功能                  |
| ------------------------------- | --------------------- |
| `Space`                         | 播放 / 暂停           |
| `Home` / `End`                  | 跳至开头 / 结尾       |
| `Left` / `Right`                | 跳转 1 秒             |
| `Ctrl+Left` / `Ctrl+Right`      | 跳转 1 游戏刻         |
| `Up` / `Down`                   | 下一个 / 上一个编辑点 |
| `J` / `L`                       | 减速 / 加速播放       |
| `-` / `=`                 | 缩小 / 放大时间轴                   |
| `Ctrl+滚轮` / 横向滚轮    | 横向平移时间轴                      |
| `Alt+滚轮`                | 以光标为锚缩放时间轴                |
| `Shift+滚轮`              | 统一调整轨道高度（0.65x–2.25x）     |
| `\`                       | 缩放时间轴至全长                    |
| `K`                       | 添加相机关键帧                      |
| `Ctrl+Shift+N`            | 新建相机轨                          |
| `1` / `2` / `3`           | 切换到相机 1 / 2 / 3                |
| `I` / `O`                 | 标记导出头 / 尾                     |
| `Delete` / `Backspace`    | 删除选中项                          |
| `Ctrl+Z` / `Ctrl+Y`       | 撤销 / 重做                         |
| `Ctrl+S`                  | 保存工程                            |
| `Ctrl+E`                  | 打开检查器「导出」页                |
| `Ctrl+Shift+F`            | 最大化 / 还原视口                   |
| `Ctrl+-` / `Ctrl+=`       | 缩小 / 放大界面（附提示）           |
| `Ctrl+0`                  | 重置界面缩放（附提示）              |
| `Esc`（轻按）             | 关闭浮层 / 打开原生暂停菜单         |
| `Esc`（长按 0.8 秒）      | 退出回放并保存                      |

编辑器打开时键盘归编辑器所有。在游戏视口上按住鼠标左键可操控观察者相机，按住期间快捷键暂停响应。在时间轴上直接使用滚轮可纵向滚动轨道。

**设置**页提供连续界面缩放滑块（`0.75`–`2.50`，步进 `5%`），`自动`档在桌面端上限为**大**（`1.5x`）。缩放快捷键同时支持 `Ctrl+Shift+-` / `Ctrl+Shift+=` / `Ctrl+Shift+0` 及小键盘对应按键，并显示缩放百分比提示。

轻按 `Esc` 会优先关闭打开的弹窗、模态框、抽屉或最大化视口；否则在桌面端会立即打开原生暂停菜单（即使选中了关键帧或正在捕获相机输入）。视频导出进行期间，`Esc` 不会打开暂停菜单。桌面端长按 `Esc`（`0.8 秒`）可退出回放编辑器，直接返回主菜单（`start_screen`）并自动重新打开回放浏览器。

## 实验性视频导出

以下导出选项适用于 Windows 与 Android；可用编码器和容器后端因平台和设备而异。

在检查器中打开**导出**页签（或按 `Ctrl+E`、选择**文件 > 导出…**，或从片段/场景菜单触发导出）。导出设置现已整合进检查器的**导出**页，导出进度面板支持**暂停**／**继续**和**取消导出**：

- **预设与范围**：内置预设（1080p H.264、4K H.265、抠像 ProRes、GIF 等）及自定义保存预设，支持选择范围（当前场景启用片段、入出点区间或单片段；合并为单条视频或按片段分开导出；固定间隔或延时轨道驱动的延时摄影）。建议先通过播放头按钮或 `I` / `O` 快捷键选取短区间并以 30 FPS 试导。
- **输出与格式**：输出名称、文件夹（默认 `mods/playback/exports`）、容器格式（**MP4**、**MKV**、**MOV**、**WebM**、**GIF**、**PNG 序列**）、视频编码（**H.264**、**H.265**、**AV1**、**VP9**、**ProRes**，依容器支持情况自动适配）、编码器后端（**自动**、**软件**或检测到的 **NVIDIA NVENC**、**AMD AMF**、**Intel QSV** 与 **Media Foundation** 硬件编码器）、质量档位、分辨率、帧率、SSAA、预热帧以及**隐藏 HUD**。
- **背景与透明通道**：使用原版渲染器（主世界且镜头不在水/熔岩中）并选择 **PNG 序列**、**ProRes 4444**（MOV/MKV）或 **VP9**（WebM）时，可开启**透明背景**。导出时会在超采样阶段以抠像色渲染天空并在降采样前去除背景。
- **音频**：启用或关闭游戏音频与外部音频轨，选择单声道或立体声，受支持容器可选 AAC（默认）、Opus 或 FLAC。GIF 与 PNG 序列启用音频时会在旁生成未压缩的 `.audio.wav`。
- **高级**：额外渲染次数（默认 `0`）。额外渲染会在不保存结果的情况下多渲染若干轮，帮助时间累积光照效果收敛，每轮都会增加一次完整渲染耗时。

输入的数值立即生效，并限制在允许范围内。预览音量和静音独立于所有导出音频设置。

导出器按回放时间逐帧确定性渲染而非实时录屏，在 Windows（`avcodec-62.dll` / `avformat-62.dll` / `swscale-9.dll` / `swresample-6.dll` / `avutil-60.dll`）和 Android（静态链接 `x264`、`libvpx` 与 `MediaCodec`）上均使用内置的进程内 FFmpeg 8.1.2 库。

| 渲染后端 | 格式                                    | SSAA       |
| -------- | --------------------------------------- | ---------- |
| D3D12    | MP4、MKV、MOV、WebM、GIF、PNG 序列      | 1x、2x、4x |
| D3D11    | MP4、MKV、MOV、WebM、GIF、PNG 序列      | 1x         |

> [!IMPORTANT]
> 所有后端的视频导出都仍是实验性功能；上表仅描述采集能力，不是稳定性保证。建议使用原版标准／精美画质，并先导出短片段。相机所在区域必须存在于录像中，无法重建未录制的地形。跨维度加载、回放状态准备、UI 稳定和渲染器预热都有超时限制，录像数据缺失仍可能导致目标场景无法渲染。遇到规则网格／抖动图案或加载警告时请保留日志。

开发说明见[源码构建](building.zh-CN.md)，发行历史见[更新日志](../CHANGELOG.md)。
