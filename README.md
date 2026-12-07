<div align="center">
  <img src="assets/pack_icon.png" alt="Playback icon" width="160">
  <h1>Playback</h1>
  <p><strong>Record, revisit, and replay Minecraft Bedrock.</strong></p>
  <p>An open-source Minecraft Bedrock replay recorder and cinematic camera editor for LeviLamina on Windows x64 and experimental PreLoader on Android ARM64, with experimental video export on Windows.</p>

  <p>
    <img src="https://img.shields.io/badge/release-v0.4.3-4c8bf5?style=flat-square" alt="Playback v0.4.3">
    <img src="https://img.shields.io/badge/Minecraft%20Bedrock-Windows%20x64-62b47a?style=flat-square" alt="Minecraft Bedrock for Windows x64">
    <img src="https://img.shields.io/badge/Android%20ARM64-experimental-e69f00?style=flat-square" alt="Android ARM64 experimental">
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=flat-square" alt="AGPL-3.0 license"></a>
  </p>

  <p>
    <a href="docs/getting-started.md">Get started</a>
    ·
    <a href="#mod-compatibility-and-sdk">Mod SDK</a>
    ·
    <a href="https://github.com/wo55555/Playback/releases">Releases</a>
    ·
    <a href="CHANGELOG.md">Changelog</a>
    ·
    <a href="https://github.com/wo55555/Playback/issues">Report an issue</a>
    ·
    <a href="CONTRIBUTING.md">Contributing</a>
    ·
    <a href="#code-of-conduct">Code of Conduct</a>
    ·
    <a href="README_ZH.md">简体中文</a>
  </p>

  <p>
    <a href="https://discord.gg/qKrT38mFh7"><img src="https://img.shields.io/discord/1531092797367652403?style=for-the-badge&amp;logo=discord" alt="Playback Discord online member count"></a>
    <a href="https://qm.qq.com/q/ufJatMDcha"><img src="https://img.shields.io/badge/QQ-Join%20group-EA0000?style=for-the-badge&amp;logo=qq&amp;logoColor=white" alt="Join the Playback QQ group"></a>
  </p>
</div>

> [!WARNING]
> Playback is still in an early stage of development. All currently published releases are prereleases. Keep backups of important worlds and recordings; replay compatibility is not guaranteed across Minecraft, LeviLamina, PreLoader, or Playback version changes.

Playback records client-visible Minecraft Bedrock sessions into portable replay archives, opens them in an isolated local replay world, and provides timeline-based cinematic camera keyframes. Experimental multi-format video and PNG-sequence export is available on Windows for testing.

## Quick Start

> [!IMPORTANT]
> Use a clean LeviLamina (Windows) or LeviLauncher / PreLoader (Android) instance when possible. Broad compatibility with other mods is not currently guaranteed.

### Windows x64 (LeviLamina)

1. Create or select a clean LeviLamina client instance for the target Minecraft version.
2. Install the matching Playback variant through LeviLauncher/Lip (for example `client_mc26_20`) or extract `Playback-mc<ver>-windows-x64.zip` from Releases.
3. Launch the game, record with `record start` / `record pause` / `record stop` (or the pause-menu recording buttons), then open the exported replay from the main-menu **Playback** browser.

### Android ARM64 (Experimental, LeviLauncher / PreLoader)

1. Install a supported Minecraft Bedrock `arm64-v8a` (`1.26.1x`–`1.26.6x`) instance in LeviLauncher with PreLoader enabled.
2. Import the universal `playback-android-0.4.3-arm64-v8a.levipack` package as a native preload mod.
3. Launch the game and use the floating launcher pill or main-menu **Playback** entry to record, browse replays, and edit cameras in the touch-first workspace.

See the [installation and usage guide](docs/getting-started.md) for screenshots, exact Lip commands, manual installation, Android touch controls, recording, and replay instructions.

## Showcase

<p align="center">
  <strong>Main menu integration</strong><br>
  <img src="docs/images/showcase/en/main-menu.webp" alt="Playback entry on the Minecraft main menu" width="900">
</p>

<p align="center">
  <strong>Native replay browser</strong><br>
  <img src="docs/images/showcase/en/replay-browser.webp" alt="Playback replay browser" width="900">
</p>

<p align="center">
  <strong>Replay preview and file details</strong><br>
  <img src="docs/images/showcase/en/replay-details.webp" alt="Playback replay preview, metadata, and file actions" width="900">
</p>

<p align="center">
  <strong>In-game timeline editor</strong><br>
  <img src="docs/images/showcase/en/timeline-editor.webp" alt="Playback in-game timeline editor" width="900">
</p>

> [!NOTE]
> The UI is still under active development, and the current interface does not represent the final design.

## Minecraft Bedrock Replay and Camera Features

- **Session capture** — Records loaded chunks, block actors, entity movement, player state, time, and selected client-safe game packets.
- **Multiplayer chunk compatibility** — Preserves local-world chunk handling while capturing portable replay data after client decoding on servers that use alternate chunk transport modes.
- **Low-impact recording** — Writes replay snapshots and timeline data asynchronously to reduce recording stalls.
- **Portable archives** — Exports recordings as replay files that are easy to store and share.
- **Isolated playback** — Opens recordings from a native main-menu browser in a dedicated local replay world.
- **Replay browser** — Searches, imports, filters, sorts, renames, deletes, and opens replay files, with grid and list views.
- **Replay thumbnails** — Captures a preview image during recording when the game is in a menu-free state.
- **Timeline controls** — Supports play, pause, seek, speed control, and quick navigation during replay.
- **Timeline editor** — Provides zoomable tracks, resizable panels, camera/sequence/entity-segment editing, and undo/redo, with projects saved next to the replay data and restored on reopen.
- **Server custom blocks and dimensions** — Registers block types recorded from the server and resolves custom dimensions by name, so modded worlds replay with their own geometry, materials, and dimension layout.
- **Cinematic camera keyframes** — Captures position, yaw, pitch, roll, and FOV with Smooth, Linear, Ease, Hold, Hermite, and Cubic Bezier interpolation.
- **Dimension-aware camera paths** — Splits camera tracks at every dimension change so preview and export never interpolate through unrelated worlds.
- **First-person follow** — Views the replay through the recorder, another player, or any entity, with the recorded HUD, held maps, view bobbing, and portal and sleep effects.
- **World visibility & sky controls** — Provides a World inspector page with per-entity hide/show, category and particle render filters, solid-color sky / transparent-background export on the vanilla renderer, and preview composition guides (rule of thirds, center cross, safe frame).
- **Preview controls** — Choose visible HUD elements, Player and Mob Name Tags, and adjust preview volume, mute, and silence while paused without changing exported audio. Recorded containers and server forms are previewed when following the recorder in first person.
- **Expanded video export (Windows)** — Inspector Export page with built-in and custom presets, pause/resume, MP4/MKV/MOV/WebM/GIF/PNG sequences, H.264/H.265/AV1/VP9/ProRes (with GPU hardware encoding where supported), optional mono/stereo AAC, Opus, or FLAC audio (or sidecar WAV), SSAA, warm-up frames, extra renders, and bundled FFmpeg 8.1.2.
- **D3D11 and D3D12 capture (Windows)** — Supports the native renderer on both backends; D3D12 supports 1x/2x/4x SSAA and D3D11 uses 1x.
- **Experimental Android ARM64 & touch workspace** — Single universal `.levipack` supporting Minecraft Bedrock `1.26.1x`–`1.26.6x` via runtime symbol adaptation, touch-first compact editor shell with safe-area bars, collapsible floating launcher pill, draggable timeline sheet, and virtual camera joystick/orbit pad.
- **Bilingual UI** — Localizes commands, the native replay UI, and the resource-pack main-menu button in English and Simplified Chinese.
- **Third-party mod SDK** — Exposes a versioned, zero-dependency V1 C ABI and the companion header-only C++20 [playback-sdk](https://github.com/wo55555/playback-sdk) so client mods can adapt HUDs, cameras, clocks, and custom client-only state or events to replay and export.

## Latest Changes

`v0.4.3` introduces a versioned, zero-dependency V1 C ABI compatibility header and exported API table (paired with the standalone [playback-sdk](https://github.com/wo55555/playback-sdk)) across MC 26.10, MC 26.20, MC 26.40, MC 26.51, and MC 26.60, letting third-party mods query Playback state lock-free and record or replay custom mod state and event data natively inside replay archives (replacing the built-in OptiPiston bridge). This release also adds in-memory mod sound effect recording and offline video export with free-camera and third-person distance attenuation, first-person mod HUD overlay visibility synchronization, a configurable `ignoredCustomPackets` list, a persistent recording indicator position setting (`top_right`, `top_left`, or `hidden`), and independent Player and Mob Name Tags toggles.

This unified branch consolidates all Windows x64 targets (`26.10`–`26.60`) into a single codebase driven by `targets/matrix.json`, adds the World inspector page (entity visibility, render filters, solid-color sky, and transparent-background keying on the vanilla renderer), expands the Export inspector page (presets, pause/resume, MP4/MKV/MOV/WebM/GIF/PNG with H.264/H.265/AV1/VP9/ProRes, hardware encoders, and bundled FFmpeg 8.1.2 on Windows), adds preview composition guides, and introduces the experimental universal Android ARM64 build (`1.26.1x`–`1.26.6x`) with a touch-first compact UI.

Playback also suspends background world simulation on the local replay world's integrated server and significantly speeds up backward and cross-dimension timeline seeks while coalescing rapid scrubbing. Fixes resolve Always Day and locked daylight-cycle worlds, add-on entity and first-person/third-person attachable animations, mob walking and airborne animations, backward-seek block and empty-subchunk reversion, chunk-entry preview pauses, live weather and fog synchronization, free-camera positioning clear of the recorded player, and camera-track / rolled-export one-block jumps. The `26.60` line now requires LeviLamina `>=26.60.12 <26.61.0`. See the limitations below before using experimental renderer paths.

> [!CAUTION]
> Playback releases are still prereleases and may make incompatible format or configuration changes. Replays recorded before `v0.4.0` are not supported and must be recorded again; older archives may not be detected as incompatible. The camera switch track was removed, and its data in earlier editor projects is dropped. Back up existing recordings and projects before upgrading; no migration is provided.

> [!IMPORTANT]
> The **Playback** main-menu button still uses a lightweight UI resource pack. Complete Lip and release-ZIP installations include it under `mods/playback/resource_packs/playback-ui/`; the Release also provides `playback-ui.mcpack` for standalone manual import.

See the full [changelog](CHANGELOG.md) for release history and detailed changes.

## Compatibility

### Windows x64 (LeviLamina)

Playback now builds all active Windows x64 targets from a single codebase defined in `targets/matrix.json`. Unified releases publish all active Windows ZIP archives, `playback-ui.mcpack`, and the experimental Android `.levipack` under a single `v<version>` release tag (while existing `v0.4.3-mc*` tags remain available on GitHub Releases). Install only the package matching your Minecraft and LeviLamina runtime.

| Target ID | Minecraft / LeviLamina | Lip variant | Windows ZIP asset | Status |
| --- | --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `Playback-mc26.10-windows-x64.zip` | Prerelease |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `Playback-mc26.20-windows-x64.zip` | Prerelease |
| `win-x64-26.40` | `26.40.*` (`>=26.40.5 <26.50.0`) | `client_mc26_40` | `Playback-mc26.40-windows-x64.zip` | Prerelease |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `Playback-mc26.50-windows-x64.zip` | Prerelease |
| `win-x64-26.60` | `26.60.*` (`>=26.60.12 <26.61.0` for `1.26.60.5`) | `client_mc26_60` | `Playback-mc26.60-windows-x64.zip` | Prerelease |

All Windows targets run as client-only LeviLamina mods on Windows x64. The `win-x64-26.50` target (`client_mc26_50`) targets Minecraft 26.51. The `win-x64-26.60` target (`client_mc26_60`) requires Minecraft `1.26.60.5` and LeviLamina `>=26.60.12 <26.61.0`; other 26.60 game builds are not supported. The 26.40 dependency range is `>=26.40.5 <26.50.0`.

### Android ARM64 (Experimental)

| Package | ABI / Loader | Supported Minecraft Bedrock Android | Status |
| --- | --- | --- | --- |
| `playback-android-0.4.3-arm64-v8a.levipack` | `arm64-v8a` · LeviLauncher / PreLoader (`preload-native`) | `1.26.1x` through `1.26.6x` (`1.26.10`–`1.26.66`) | Experimental |

The Android package is a single universal binary that adapts across `1.26.1x`–`1.26.6x` via runtime symbol resolution. Offline video export with FFmpeg is Windows-only; Android currently focuses on recording, replay playback, and touch-first camera/timeline editing.

> [!NOTE]
> `0.2.0` was deliberately skipped on MC 26.20. Video export did not work on that runtime: the 26.20 headers mis-declare a struct alignment, so the capture path read a render-item count from padding, classified every submission as overlay-only, and stalled every export on frame 0. The 26.20 line therefore goes from `v0.1.2-mc26.20` straight to `v0.2.1-mc26.20`, which carries the fix. The MC 26.10 line is unaffected and did publish `v0.2.0-mc26.10`.

> [!TIP]
> Playback is a client-only mod that can record sessions in both local worlds and multiplayer servers.

## Mod Compatibility and SDK

Starting in `v0.4.3`, Playback exports a stable, zero-dependency V1 C ABI (`playback_acquire_api(1)`) and provides the companion MIT-licensed, header-only C++20 SDK at **[wo55555/playback-sdk](https://github.com/wo55555/playback-sdk)** (`v1.0.0-alpha.1`). Third-party LeviLamina client mods can integrate without linking against Playback—when Playback is not installed, all SDK calls degrade cleanly to safe no-ops.

- **Runtime policy gating (no channels needed)** — Query recording, replay, preview, export, seek catch-up, HUD visibility, input/camera control, and the currently viewed actor lock-free (`shouldRenderModHud()`, `shouldPlayEffects()`, `allowsPlayerInput()`, `allowsCameraControl()`, `viewActorId()`).
- **Timeline clock and session lifecycle** — Drive procedural animations, springs, and particle emitters with `TimelineClock` instead of wall-clock time so slow motion, pause, seek, and offline export stay smooth, and react to replay/seek/export transitions via `observeSession()`.
- **Custom client-only state and events** — Persist client-only state and one-shot effects directly in replay archives using declarative `Schema<T>`, `LocalVar<T>` / `ActorVar<T>` / `GlobalVar<T>`, `Effect<T>`, and sub-tick interpolation (or `StateChannel<T>` / `EventChannel<T>` directly), plus `RenderMirror<T>` for render-thread snapshots and `FakePlayback` for offline unit tests.

### Quick Integration

- **Single header:** Copy [`dist/playback_sdk.hpp`](https://github.com/wo55555/playback-sdk/blob/main/dist/playback_sdk.hpp) into your mod source tree (or download it from [playback-sdk Releases](https://github.com/wo55555/playback-sdk/releases/tag/v1.0.0-alpha.1)).
- **xmake package:** Add `add_repositories("playback-sdk https://github.com/wo55555/playback-sdk")` and `add_requires("playback-sdk 1.0.0-alpha.1")`.
- **Optional dependency:** Declare `"optionalDependencies": [{ "name": "playback" }]` in your mod's `manifest.json` so Playback loads before your mod when present.
- **C / FFI:** Use [`include/playback/sdk/abi.h`](https://github.com/wo55555/playback-sdk/blob/main/include/playback/sdk/abi.h) (identical to `include/playback/CompatApi.h` in this repository).
- **Documentation:** [Topic Guides](https://github.com/wo55555/playback-sdk/blob/main/docs/guides/README.md) · [Step-by-Step Tutorial](https://github.com/wo55555/playback-sdk/blob/main/docs/tutorial.md) · [Integration Guide](https://github.com/wo55555/playback-sdk/blob/main/docs/integration.md) · [C ABI Reference](https://github.com/wo55555/playback-sdk/blob/main/docs/abi.md)

## Build From Source

Windows x64 targets build from the single unified codebase using xmake (Visual Studio MSVC or LLVM `clang-cl`, per `targets/matrix.json`), and the experimental universal Android ARM64 package builds with CMake and Android NDK. See the [source-build guide](docs/building.md) for target selection, exact build commands, output layout, and dependency troubleshooting.

## Commands

| Command                     | Description                                                           |
| --------------------------- | --------------------------------------------------------------------- |
| `playback version`          | Show the loaded Playback version.                                     |
| `record start`              | Start or resume recording the current world.                          |
| `record pause`              | Pause the active recording.                                           |
| `record stop`               | Stop recording and export the replay.                                 |
| `record rate [20-120]`      | Show or set the local player's view samples per second until restart. |
| `record indicator [top_right\|top_left\|hidden\|on\|off]` | Set the on-screen recording indicator position or toggle visibility.  |

## Languages

Playback currently includes English (`en_US`) and Simplified Chinese (`zh_CN`) translations stored in `src/lang/`.

## Frequently Asked Questions

### What is Playback?

Playback is a native Minecraft Bedrock replay recorder and camera editor for Windows x64 (LeviLamina) and experimental Android ARM64 (PreLoader / LeviLauncher). It stores client-visible session data and reconstructs it in a separate local replay world.

### Can Playback record multiplayer servers?

Yes. Playback is client-only and can record the chunks, entities, and selected packets visible to the client in local worlds or multiplayer sessions. The August 20, 2026 hotfix improves recording for servers that use alternate chunk transport or custom entity registries. Replays recorded before the fix cannot recover data that was never saved and may need to be recorded again.

### Can Playback export a replay to video?

Yes, experimentally on Windows. The Export page supports MP4, MKV, MOV, WebM, GIF, and PNG sequences with H.264, H.265, AV1, VP9, or ProRes video (using NVIDIA, AMD, Intel, or Media Foundation hardware encoders when supported) and optional mono or stereo AAC, Opus, or FLAC audio (or a sidecar `.audio.wav` for GIF and PNG sequences). Transparent backgrounds are supported on the vanilla renderer via PNG sequences, ProRes 4444 (MOV/MKV), or VP9 (WebM). Preview volume and mute do not affect exports. Offline FFmpeg export is Windows-only; Android currently focuses on recording, replay playback, and touch-first editing.

### Do camera keyframes interpolate across dimensions?

No. Every recorded dimension change splits the camera timeline, including transitions through dimensions that contain no camera keyframes.

### Which Playback build should I install?

Use the matching entry in [Compatibility](#compatibility). On Windows, match your Minecraft and LeviLamina version (`26.51.*` uses `win-x64-26.50` / `client_mc26_50` / `Playback-mc26.50-windows-x64.zip`, and `win-x64-26.60` / `client_mc26_60` supports only Minecraft `1.26.60.5` with LeviLamina `>=26.60.12 <26.61.0`). On Android ARM64, install the single universal `playback-android-0.4.3-arm64-v8a.levipack` package for `1.26.1x`–`1.26.6x`.

## Development Status and Roadmap

- The recording, replay, camera, touch-first UI, and export workflows remain under active development and optimization.
- Multiplayer server recording and replay will receive further debugging; testing and feedback are welcome.
- Planned work includes broader renderer and Android version compatibility alongside additional camera tooling.

> [!TIP]
> **Testing focus:** Please report reproducible camera, cross-dimension, chunk-loading, Android touch/runtime, and export issues with the replay file, logs, GPU, renderer backend, and export settings.

## Known Limitations

- The replay format is still under development and may change during Alpha releases.
- Playback reconstructs recorded client-visible state; it is not a deterministic copy of the original server simulation.
- Pending scheduled ticks and server-owned systems such as villages, raids, and POI state are not currently persisted as authoritative simulation state.
- Video export is still experimental, and runtime issues may remain. Offline FFmpeg video export is Windows-only and is not available on Android.
- Use standard/Fancy graphics for routine recording, replay, and export. Ray tracing and Vibrant Visuals have received targeted export tests and timing fixes, but remain experimental; this is not a guarantee of broad renderer or shader-pack compatibility.
- Solid-color sky and transparent-background export require the vanilla renderer in the Overworld with the camera outside water and lava.
- Regular grid/dither patterns in some exports and occasional native dimension-loading warnings remain under investigation. Report the renderer, export settings, logs, and a short reproducible clip if affected.
- SSAA is limited to 4x on D3D12, lower when the supersampled render size does not fit, and to 1x on D3D11.
- A camera can only render chunks present in the replay data; unrecorded terrain cannot be reconstructed.
- The August 20, 2026 fix cannot retroactively restore server chunk or custom-entity registry data missing from an existing replay archive.
- Compatibility must be checked again after updating Minecraft, LeviLamina, or PreLoader.

Please report reproducible problems with logs, versions, and a minimal replay where possible.

[Open an issue](https://github.com/wo55555/Playback/issues) to report a reproducible problem.

## Contributing

See the [source-build guide](docs/building.md) and [CONTRIBUTING.md](CONTRIBUTING.md) for the build, formatting, and pull request workflow.

Please read and follow our [Code of Conduct](CODE_OF_CONDUCT.md). By participating in this project, you agree to abide by its terms.

Report security issues privately by following [SECURITY.md](SECURITY.md). Do not open a public issue for a security vulnerability.

## Code of Conduct

Playback follows the Contributor Covenant Code of Conduct. Please read [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) before participating in issues, pull requests, discussions, or community spaces.

## Acknowledgements

Special thanks to the [LeviLamina](https://github.com/LiteLDev/LeviLamina) maintainers and community for providing the native modding platform and tooling that make Playback possible, and to the [Flashback](https://github.com/Moulberry/Flashback) project and its contributors for the replay concepts and architecture that inspired Playback.

## License

Copyright (C) 2026 [wo555](https://github.com/wo55555)

Playback is released under the [GNU Affero General Public License v3.0](LICENSE). Distributed modifications must remain under AGPL-3.0 and provide their corresponding source code. Third-party components retain their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the `licenses/` directory.
