# Building Playback

[Back to README](../README.md) | [简体中文](building.zh-CN.md)

Playback uses a **single-branch unified build matrix** defined in [`targets/matrix.json`](../targets/matrix.json). All active Windows x64 targets (`26.10`–`26.60`) and the experimental universal Android ARM64 build are built from the same source tree. Both xmake and CMake read [`targets/sources.json`](../targets/sources.json) to select shared and platform-specific sources. Run `python3 scripts/check_arch.py` from the repository root to check source lists and dependency boundaries.

## Windows x64 Build (xmake)

### Requirements

- Visual Studio 2022 or 2026 with the MSVC C++ toolchain (required for `win-x64-26.10`, and provides Windows SDK/CRT headers for `clang-cl` targets)
- LLVM 22 `clang-cl` toolchain (`win-x64-26.20` through `win-x64-26.60`)
- [xmake](https://xmake.io/)
- Git
- Python 3 (used by `scripts/check_arch.py` and `scripts/check_symbols.py`)

### Active Target Matrix

| Target ID | Minecraft / LeviLamina | Lip variant | Toolchain | Windows ZIP asset |
| --- | --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `msvc` | `Playback-mc26.10-windows-x64.zip` |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `clang-cl` | `Playback-mc26.20-windows-x64.zip` |
| `win-x64-26.40` | `26.40.*` (`>=26.40.5 <26.41.0`) | `client_mc26_40` | `clang-cl` | `Playback-mc26.40-windows-x64.zip` |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `clang-cl` | `Playback-mc26.50-windows-x64.zip` |
| `win-x64-26.60` | `26.60.*` (`>=26.60.12 <26.61.0` for `1.26.60.5`) | `client_mc26_60` | `clang-cl` | `Playback-mc26.60-windows-x64.zip` |

All five targets are prereleases. `win-x64-26.50` (`client_mc26_50`) targets Minecraft `26.51.*`, and `win-x64-26.60` (`client_mc26_60`) supports only Minecraft `1.26.60.5` with LeviLamina `>=26.60.12 <26.61.0`. Setting `PLAYBACK_VERSION` overrides only the packaged version identifier, not the selected target in `targets/matrix.json`.

### Configure, Test, and Build

Select a Windows target with `--target_id=<id>` or `--mc=26.20`. Build the mod and standalone UI preview, then build and run both offline test suites:

```powershell
xmake f -a x64 -m release -p windows --target_type=client --target_id=win-x64-26.20 -y
xmake build playback
xmake build ui-preview
xmake build playback_unit_tests
xmake run playback_unit_tests
xmake build playback_integration_tests
xmake run playback_integration_tests
```

Xmake stages all packaged output under `<builddir>/bin/`, leaving the source tree's `bin/` untouched. All `bin/` paths below are relative to the build directory selected with `xmake f -o <builddir>`.

The packaged mod is written to `bin/playback/`. Native translations are copied to `bin/playback/lang/`, the icon font is copied to `bin/playback/fonts/`, and the lightweight main-menu button pack is installed under `bin/playback/resource_packs/playback-ui/`. The same button pack is generated as `bin/playback-ui.mcpack` for standalone manual import; it does not contain the replay browser, which is rendered natively.

Xmake builds the pinned **FFmpeg 8.1.2** in-process shared libraries (`playback-ffmpeg`, trimmed to Playback's supported containers and encoders: MP4, MKV, MOV, WebM, GIF, and PNG sequences; H.264, H.265, AV1, VP9, and ProRes video with NVENC/AMF/QSV/Media Foundation hardware encoder support; and AAC, Opus, and FLAC audio) and copies the 5 self-contained DLLs (`avutil-60.dll`, `swresample-6.dll`, `swscale-9.dll`, `avcodec-62.dll`, `avformat-62.dll`) to `bin/playback/`. Release users do not need to install FFmpeg separately. The first source build downloads and compiles this toolchain, so dependency setup takes longer than subsequent cached builds.

After building, verify `bin/playback/manifest.json` matches the selected target and version, confirm the 5 bundled FFmpeg DLLs (`avutil-60.dll`, `swresample-6.dll`, `swscale-9.dll`, `avcodec-62.dll`, `avformat-62.dll`) exist in `bin/playback/`, and run `git diff --check`. For runtime changes, record a fresh replay on each target version and export short 30 FPS MP4 and PNG clips with standard/Fancy graphics. Check audio-enabled exports for complete audio and test the changed options; renderer-specific changes also need tests on the affected graphics path.

### Refresh Dependencies (Windows)

If prelink reports that `bedrock_runtime_data` cannot be found, refresh the package configuration and rebuild:

```powershell
xmake repo -u
xmake f -c -a x64 -m release -p windows --target_type=client --target_id=win-x64-26.20 -y
xmake -r -y
```

## Android ARM64 Build (CMake + Android NDK)

The experimental universal Android ARM64 build compiles a single `libplayback_android.so` and packages it as a `preload-native` `.levipack` supporting Minecraft Bedrock Android `1.26.1x` through `1.26.6x`.

### Requirements

- Android NDK (`r28+`)
- CMake `>= 3.22`
- Ninja
- Python 3
- Set `ANDROID_NDK_HOME` to the NDK root. Build the static ARM64 FFmpeg libraries before configuring CMake, or point `PLAYBACK_ANDROID_FFMPEG_DIR` at an existing prefix containing `include/` and `lib/`.

### Configure and Build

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

Run both test executables on an ARM64 Android device or emulator. The verifier checks the archive and version; omit `--require-stripped` if you disabled `PLAYBACK_STRIP_LEVIPACK`.

The build stages `manifest.json`, `libplayback_android.so`, `fonts/lucide.ttf`, `lang/*.json`, and `resources/` into the universal package at:

- `build-android/playback-android-0.5.0-arm64-v8a.levipack`

### Dependencies and Optional Overrides

`android/CMakeLists.txt` automatically fetches third-party dependencies via CMake `FetchContent` (such as `nlohmann_json`, `boost_pfr`, `magic_enum`, `fmt`, `lunasvg`, `preloader_android`, `snappy`, `libzip`, `stduuid`, and `xxhash`). For offline builds, pre-cached checkouts, or packaging customization, pass CMake `-D` options or set matching environment variables:

- `PLAYBACK_OFFLINE_DEPS_DIR`: Root directory containing pre-fetched `FetchContent` dependency directories.
- `PLAYBACK_IMGUI_DIR`: Path to the Dear ImGui source directory.
- `PLAYBACK_GLM_INCLUDE_DIR`: Path to the GLM include directory.
- `PLAYBACK_STB_INCLUDE_DIR`: Path to the stb include directory.
- `PLAYBACK_FREETYPE_DIR`: Optional path to a FreeType source directory (enables `IMGUI_ENABLE_FREETYPE` for CFF2/VF CJK system font rendering).
- `PLAYBACK_STRIP_LEVIPACK`: Controls stripping debug symbols when packaging the `.levipack` archive.

## Pre-Release Checklist

Before publishing a unified release, keep these files and checks aligned:

- `version` in `targets/matrix.json`.
- `version` and `variants` (Windows `client_mc26_10`–`client_mc26_60` plus the default `android-arm64` `mcmod` variant) in `lip.toml`.
- `version` in `android/manifest.json`.
- The current entry and comparison links in `CHANGELOG.md`.
- `python3 scripts/check_arch.py` and `git diff --check`.
- Release badges, compatibility tables, installation commands, and compatibility notes in the bilingual documentation (`README.md`, `README_ZH.md`, `docs/getting-started.md`, `docs/getting-started.zh-CN.md`, `docs/building.md`, and `docs/building.zh-CN.md`).
- Header and module version arrays in `resources/manifest.json` only when the resource pack itself changes semantically.

External schema fields such as `lip.toml` `format` (`4`) and resource-pack `format_version` are not Playback release versions and must not be changed as part of a version bump.

Before submitting changes, follow the formatting and validation requirements in [CONTRIBUTING.md](../CONTRIBUTING.md).
