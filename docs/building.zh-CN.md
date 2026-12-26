# 构建 Playback

[返回主文档](../README_ZH.md) | [English](building.md)

Playback 采用单一代码库与统一构建矩阵（[`targets/matrix.json`](../targets/matrix.json)），所有活跃的 Windows x64 目标（`26.10`–`26.60`）以及实验性通用 Android ARM64 构建均在同一源码树上完成配置与打包。xmake 和 CMake 均读取 [`targets/sources.json`](../targets/sources.json)，按目标选取共享源码和平台专用源码。在仓库根目录运行 `python3 scripts/check_arch.py` 检查源码清单与依赖边界。

## Windows x64 构建（xmake）

### 环境要求

- 带有 MSVC C++ 工具链的 Visual Studio 2022 或 2026（`win-x64-26.10` 需要 MSVC，其余 `clang-cl` 目标也依赖其 Windows SDK / CRT 头文件）
- LLVM 22 `clang-cl` 工具链（用于 `win-x64-26.20` 至 `win-x64-26.60`）
- [xmake](https://xmake.io/)
- Git
- Python 3（用于 `scripts/check_arch.py` 与 `scripts/check_symbols.py`）

### 活跃目标矩阵

| 目标 ID | Minecraft / LeviLamina | Lip 变体 | 工具链 | Windows ZIP 产物 |
| --- | --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `msvc` | `Playback-mc26.10-windows-x64.zip` |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `clang-cl` | `Playback-mc26.20-windows-x64.zip` |
| `win-x64-26.40` | `26.40.*`（`>=26.40.5 <26.41.0`） | `client_mc26_40` | `clang-cl` | `Playback-mc26.40-windows-x64.zip` |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `clang-cl` | `Playback-mc26.50-windows-x64.zip` |
| `win-x64-26.60` | `26.60.*`（`1.26.60.5` 需 `>=26.60.12 <26.61.0`） | `client_mc26_60` | `clang-cl` | `Playback-mc26.60-windows-x64.zip` |

上表五个目标均为预发布版本。`win-x64-26.50`（`client_mc26_50`）对应 Minecraft `26.51.*`，`win-x64-26.60`（`client_mc26_60`）仅支持 Minecraft `1.26.60.5` 与 LeviLamina `>=26.60.12 <26.61.0`。设置 `PLAYBACK_VERSION` 仅覆盖打包版本号，不会改变 `targets/matrix.json` 所选的目标。

### 配置、单元测试与构建

通过 `--target_id=<id>` 或简写 `--mc=26.20` 选择 Windows 目标，构建模组和独立 UI 预览程序，再构建并运行两组离线测试：

```powershell
xmake f -a x64 -m release -p windows --target_type=client --target_id=win-x64-26.20 -y
xmake build playback
xmake build ui-preview
xmake build playback_unit_tests
xmake run playback_unit_tests
xmake build playback_integration_tests
xmake run playback_integration_tests
```

下文的 `bin/` 均相对于 `xmake f -o <builddir>` 指定的构建目录。打包后的模组位于 `bin/playback/`。原生界面翻译会复制到 `bin/playback/lang/`，图标字体会复制到 `bin/playback/fonts/`，轻量主菜单按钮资源包会安装到 `bin/playback/resource_packs/playback-ui/`。同一按钮资源包还会生成为 `bin/playback-ui.mcpack`，供单独手动导入；原生回放浏览器不在该资源包内。

Xmake 会构建固定版本的 **FFmpeg 8.1.2** 进程内共享库（`playback-ffmpeg`，仅保留 Playback 支持的容器与编码器：MP4、MKV、MOV、WebM、GIF 和 PNG 序列，H.264、H.265、AV1、VP9 和 ProRes 视频编码及 NVENC/AMF/QSV/Media Foundation 硬件编码支持，以及 AAC、Opus 和 FLAC 音频编码），并将 5 个自包含 DLL（`avutil-60.dll`、`swresample-6.dll`、`swscale-9.dll`、`avcodec-62.dll`、`avformat-62.dll`）复制到 `bin/playback/`。发行版用户无需单独安装 FFmpeg。首次源码构建需要下载并编译这套工具链，因此依赖配置会比后续命中缓存的构建耗时更长。

构建后请确认 `bin/playback/manifest.json` 与所选目标及版本一致，确认 `bin/playback/` 下存在上述 5 个 FFmpeg DLL，并运行 `git diff --check`。运行时改动应在各目标版本重新录制，并以原版标准／精美画质导出简短的 30 FPS MP4 和 PNG 片段。启用音频时检查音频完整性，并验证改动的选项；特定渲染路径的改动还需在对应画质下测试。

### 刷新依赖（Windows）

如果 prelink 报告无法找到 `bedrock_runtime_data`，请刷新包配置并重新构建：

```powershell
xmake repo -u
xmake f -c -a x64 -m release -p windows --target_type=client --target_id=win-x64-26.20 -y
xmake -r -y
```

## Android ARM64 构建（CMake + Android NDK）

实验性通用 Android ARM64 构建生成单个 `libplayback_android.so`，并打包为支持 Android Minecraft 基岩版 `1.26.1x` 至 `1.26.6x` 的 `preload-native` 格式 `.levipack`。

### 环境要求

- Android NDK（`r28+`）
- CMake `>= 3.22`
- Ninja
- Python 3
- 将 `ANDROID_NDK_HOME` 设为 NDK 根目录。配置 CMake 前先构建 ARM64 静态 FFmpeg 库，或将 `PLAYBACK_ANDROID_FFMPEG_DIR` 指向已有的包含 `include/` 与 `lib/` 的安装目录。

### 配置与构建

```bash
bash scripts/build_ffmpeg_android.sh --ndk "$ANDROID_NDK_HOME" --prefix "$PWD/build-android-ffmpeg" --api 26

cmake -S android -B build-android -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-26 \
  -DPLAYBACK_ANDROID_FFMPEG_DIR="$PWD/build-android-ffmpeg" \
  -DPLAYBACK_BUILD_TESTS=ON \
  -DCMAKE_BUILD_TYPE=Release

cmake --build build-android --target playback_android playback_android_levipack -j
cmake --build build-android --target playback_android_unit_tests playback_android_integration_tests -j
python3 scripts/verify_levipack.py build-android/playback-android-0.5.0-arm64-v8a.levipack --expected-version 0.5.0 --require-stripped
```

请在 ARM64 Android 设备或模拟器上运行两个测试程序。校验脚本会检查归档及版本；若关闭了 `PLAYBACK_STRIP_LEVIPACK`，请省略 `--require-stripped`。

构建产物会将 `manifest.json`、`libplayback_android.so`、`fonts/lucide.ttf`、`lang/*.json` 与 `resources/` 打包为通用安装包：

- `build-android/playback-android-0.5.0-arm64-v8a.levipack`

### 依赖管理与可选离线覆盖

`android/CMakeLists.txt` 默认通过 CMake `FetchContent` 自动拉取第三方依赖（包括 `nlohmann_json`、`boost_pfr`、`magic_enum`、`fmt`、`lunasvg`、`preloader_android`、`snappy`、`libzip`、`stduuid` 与 `xxhash`）。如需离线构建、使用本地缓存源码或自定义打包行为，可通过 CMake `-D` 参数或同名环境变量覆盖：

- `PLAYBACK_OFFLINE_DEPS_DIR`：预缓存 `FetchContent` 依赖源码的根目录。
- `PLAYBACK_IMGUI_DIR`：Dear ImGui 源码目录路径。
- `PLAYBACK_GLM_INCLUDE_DIR`：GLM 头文件目录路径。
- `PLAYBACK_STB_INCLUDE_DIR`：stb 头文件目录路径。
- `PLAYBACK_FREETYPE_DIR`：可选的 FreeType 源码目录路径（启用 `IMGUI_ENABLE_FREETYPE` 以支持 CFF2/VF 中文字体渲染）。
- `PLAYBACK_STRIP_LEVIPACK`：控制打包 `.levipack` 时是否剥离调试符号。

## 发布前检查清单

发布统一版本前，请同步核对以下文件与检查项：

- `targets/matrix.json` 中的 `version`。
- `lip.toml` 中的 `version` 及各 `variants`（Windows 的 `client_mc26_10`–`client_mc26_60` 与默认的 `android-arm64` `mcmod` 变体）。
- `android/manifest.json` 中的 `version`。
- `CHANGELOG.md` 顶部的当前版本条目和比较链接。
- 运行 `python3 scripts/check_arch.py` 与 `git diff --check`。
- 同步中英文文档中的发行徽章、兼容性表、安装命令与兼容性说明（`README.md`、`README_ZH.md`、`docs/getting-started.md`、`docs/getting-started.zh-CN.md`、`docs/building.md`、`docs/building.zh-CN.md`）。
- 仅当资源包本身发生语义变化时，才更新 `resources/manifest.json` 中 header 与 module 的版本数组。

`lip.toml` `format`（`4`）、资源包 `format_version` 等外部 schema 字段不是 Playback 发行版本，不应随版本号一起修改。

提交修改前，请遵循 [CONTRIBUTING.md](../CONTRIBUTING.md) 中的格式化和验证要求。
