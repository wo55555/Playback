# Playback Installation and Usage

[Back to README](../README.md) | [简体中文](getting-started.zh-CN.md)

## Before Installing

Playback supports **Windows x64** (LeviLamina client mod) and **Android ARM64 (Experimental)** (PreLoader / LeviLauncher native preload mod).

### Windows x64 (LeviLamina)

The `v0.5.1` release includes five Windows ZIPs, `playback-ui.mcpack`, and the universal Android `.levipack`. Choose the Windows variant that matches your Minecraft and LeviLamina versions.

| Target ID | Minecraft / LeviLamina | Lip variant | Windows ZIP asset |
| --- | --- | --- | --- |
| `win-x64-26.10` | `26.10.*` | `client_mc26_10` | `Playback-mc26.10-windows-x64.zip` |
| `win-x64-26.20` | `26.20.*` | `client_mc26_20` | `Playback-mc26.20-windows-x64.zip` |
| `win-x64-26.40` | `26.40.*` (`>=26.40.5 <26.41.0`) | `client_mc26_40` | `Playback-mc26.40-windows-x64.zip` |
| `win-x64-26.50` | `26.51.*` | `client_mc26_50` | `Playback-mc26.50-windows-x64.zip` |
| `win-x64-26.60` | `26.60.*` (`>=26.60.12 <26.61.0` for `1.26.60.5`) | `client_mc26_60` | `Playback-mc26.60-windows-x64.zip` |

All five targets are prereleases; install only the variant that matches your instance. The `win-x64-26.50` (`client_mc26_50`) build targets Minecraft 26.51. The `win-x64-26.60` (`client_mc26_60`) build requires Minecraft `1.26.60.5` and LeviLamina `>=26.60.12 <26.61.0`. The 26.40 dependency range is `>=26.40.5 <26.41.0`.

### Android ARM64 (Experimental)

| Package | ABI / Loader | Supported Minecraft Bedrock Android |
| --- | --- | --- |
| `playback-android-0.5.1-arm64-v8a.levipack` | `arm64-v8a` · LeviLauncher / PreLoader (`preload-native`) | `1.26.1x` through `1.26.6x` (`1.26.10`–`1.26.66`) |

> [!IMPORTANT]
> Use a clean LeviLamina (Windows) or LeviLauncher / PreLoader (Android) instance without other third-party mods whenever possible. Broad mod compatibility is not currently guaranteed.

> [!WARNING]
> Use standard/Fancy graphics for routine use. Ray tracing and Vibrant Visuals have received targeted export tests, but remain experimental. Some exports still show grid/dither patterns, and occasional native dimension-loading warnings remain under investigation.

> [!CAUTION]
> `v0.5.1` is a prerelease across every target. Replays recorded before `v0.4.0` are not supported and must be recorded again; older archives may not be detected as incompatible. The camera switch track was removed, and its data in earlier editor projects is dropped. Back up recordings and projects before upgrading; no migration is provided.

## Windows Installation with LeviLauncher and Lip

The screenshots below use a `26.10` instance and are illustrative. For `26.20`, `26.40`, `26.51`, or `26.60`, follow the same steps with the matching Minecraft, LeviLamina, and Playback variant. Screenshots may show an earlier UI layout.

1. Select **Download** in the left sidebar, find the Minecraft version you want, and use its install menu to create an instance with the **LeviLamina** loader.

<p align="center">
  <img src="images/quick-start/en/install-instance.webp" alt="Open Download and install a Minecraft instance with LeviLamina" width="900">
</p>

2. Select **Instances**, open the new instance's settings, and confirm under **Loader** that the matching LeviLamina version is installed.

<p align="center">
  <img src="images/quick-start/en/verify-levilamina.webp" alt="Open Instances and verify the installed LeviLamina loader" width="900">
</p>

3. Select **Launch** to return to the main page. Choose the target instance, then select **lip** under **Content Download**.

<p align="center">
  <img src="images/quick-start/en/open-lip.webp" alt="Open the Launch page and select lip under Content Download" width="900">
</p>

4. Search for **Playback**, then open the package published by `wo55555`.

<p align="center">
  <img src="images/quick-start/en/search-playback.webp" alt="Search for Playback in lip" width="900">
</p>

5. Manually choose the release and variant (`client_mc26_10`, `client_mc26_20`, `client_mc26_40`, `client_mc26_50`, or `client_mc26_60`) whose **LL Requirement** and **Game Versions** match your instance, then select **Install** in that row. Lip does not select a Playback variant automatically.

<p align="center">
  <img src="images/quick-start/en/install-playback.webp" alt="Install a compatible Playback version with lip" width="900">
</p>

Launch or restart the game. The bundled button resource pack loads automatically, and the **Playback** button should appear on the Minecraft main menu. The Release also provides `playback-ui.mcpack` for standalone manual import.

## Windows Installation with the Lip CLI

`lip.toml` (format 4) provides per-target Windows variants (`#client_mc26_10` through `#client_mc26_60`, where `26.60` depends on bare `LeviLamina` without `#client`) plus the default `android-arm64` `mcmod` variant. Run the matching command from the root directory of the target LeviLamina instance:

```powershell
# Minecraft / LeviLamina 26.10
lip install github.com/wo55555/Playback@0.5.1#client_mc26_10

# Minecraft / LeviLamina 26.20
lip install github.com/wo55555/Playback@0.5.1#client_mc26_20

# Minecraft / LeviLamina 26.40
lip install github.com/wo55555/Playback@0.5.1#client_mc26_40

# Minecraft / LeviLamina 26.51
lip install github.com/wo55555/Playback@0.5.1#client_mc26_50

# Minecraft 1.26.60.5 / LeviLamina >=26.60.12 <26.61.0
lip install github.com/wo55555/Playback@0.5.1#client_mc26_60
```

> [!NOTE]
> The matching `#client_mc26_<ver>` variant suffix is required for multi-variant `lip.toml` installs. Always specify and verify the matching target; Lip does not select a variant automatically from the installed LeviLamina version.

## Windows Manual Installation

Download `Playback-mc<ver>-windows-x64.zip` (for example `Playback-mc26.20-windows-x64.zip`) from [Releases](https://github.com/wo55555/Playback/releases), extract its `playback` directory into the LeviLamina instance's `mods` directory, and restart the client.

## Android Installation & Touch Editor (Experimental)

Playback publishes a single universal Android ARM64 package, `playback-android-0.5.1-arm64-v8a.levipack`, built as a `preload-native` mod for **LeviLauncher / PreLoader**. It resolves runtime symbols dynamically across Minecraft Bedrock Android `1.26.1x` through `1.26.6x` (`1.26.10`–`1.26.66`).

1. Set up a Minecraft Bedrock `arm64-v8a` (`1.26.1x`–`1.26.6x`) instance in **LeviLauncher** with **PreLoader** enabled.
2. Download `playback-android-0.5.1-arm64-v8a.levipack` from [Releases](https://github.com/wo55555/Playback/releases) and import it into LeviLauncher as a native mod package (or install the default `android-arm64` `mcmod` variant, `Playback-client-android-arm64.mcmod`, via `lip.toml`).
3. Launch Minecraft. Once loaded, Playback provides:
   - **Floating launcher pill** — A collapsible, draggable pill overlay to start, pause, or stop recording and jump to the replay browser when not in a menu.
   - **Native Replay Browser** — Browse, import, rename, delete, and launch `.playback` archives directly from the main menu or pill.
   - **Touch-first compact workspace** — Safe-area-aware top bar, draggable three-detent bottom timeline sheet (with collapsed mini-scrubber), slide-over inspector drawer with horizontal tabs (**Properties**, **World**, **Export**, **Settings**), and quick-action rail.
   - **Touch camera controls** — Drag on the viewport to look, use the **Fly** button in the top bar for native movement controls, or enable the built-in virtual camera joystick and third-person **Orbit Camera** pad in **Settings**.
   - **Back-button dismissal** — Pressing Android's system Back button closes open overlays and clears the selection first; double-tapping Back within 2.0 s exits the replay and returns directly to the main menu with the replay browser reopened.

> [!NOTE]
> Android supports in-process offline video and audio export alongside recording, replay playback, and touch-first camera/timeline editing.

## Record

Join a world, open the client command console (or use the pause-menu / floating-pill recording buttons), and run:

```text
record start
record pause
record stop
```

`record start` begins or resumes recording, `record pause` pauses capture, and `record stop` finishes and exports the replay. The pause menu's icon row offers the same start, pause, finish, and cancel controls; finishing from the pause menu asks for a replay name. Exported replay archives are stored under Playback's `data/replays` directory.

`record indicator` toggles the recording indicator, and `record indicator top_right|top_left|hidden|on|off` sets its persistent corner position or visibility. `record rate [20-120]` sets how many times per second the local player's view is sampled until the game restarts; the starting value comes from `record.localPlayerUpdatesPerSecond` in the config.

## Replay

1. Return to the main menu and select **Playback** (or open the browser from the Android floating pill).
2. Choose a `.playback` or compatible `.zip` replay in the browser.
3. Wait for the isolated replay world and initial chunks to load.
4. Use the timeline to play, pause, seek, change speed, or jump to either end. Use **File > Exit Replay** (or **Exit** in the compact bar) to leave; exiting returns directly to the main menu (`start_screen`, bypassing both the legacy play menu and the OreUI worlds list) and automatically reopens the replay browser.

## Camera Editing

1. Add or select a camera in the timeline editor.
2. Move the playhead to the desired tick and use **Add Keyframe at Playhead**.
3. Edit position, yaw, pitch, roll, FOV, interpolation, and Cubic Bezier controls in the **Properties** inspector page.
4. Add more keyframes and play or scrub the replay to preview the interpolated camera. Keyframes also update the preview while paused; on desktop, hold the left mouse button over the viewport to move the free camera (or use touch look / **Fly** / virtual joystick on touch devices).

Camera interpolation is automatically split at every recorded dimension change. Keyframes in different dimension segments never interpolate through each other, including when an intermediate dimension contains no camera keyframes.

First-person and third-person tracks choose a recorded player between their first and last keyframes; overlapping tracks use the highest track in the list. The viewport's subject picker and context menu (or World entity list) can also follow a player or entity. On desktop, press `F5` to switch a followed player's first-/third-person view, or tap `Shift` alone to stop following.

From the preview toolbar, you can also toggle **Guides** (rule of thirds, center cross, and safe frame overlays) for shot framing. Guides appear only in the preview viewport and are never captured in exported frames.

## World and Preview Options

The inspector's **World** page controls what is rendered in both preview and export, alongside preview-only audio settings:

- **Entities & Render filter** — Search players and entities, hide or show individual actors, jump the camera near an entity, or toggle whole categories (players, spectators, hostile/passive mobs, item drops, XP orbs, projectiles, other entities, and particles). Hidden entities and render filters save with the project, support undo/redo, and apply to both preview and export.
- **World Environment** — Override recorded time or weather (when no Time of Day / Weather track is active), and switch **Sky** between **Vanilla** and **Solid color** (green, blue, magenta, black, white, or custom) for chroma keying on the vanilla renderer in the Overworld outside water and lava.
- **HUD & Name Tags** — Select visible HUD elements (chat, boss bar, title text, scoreboard, action bar, and hotbar; only hotbar is on by default) and toggle **Player Name Tags** and **Mob Name Tags** independently. HUD element toggles apply to exports unless **Hide HUD** removes the entire HUD; name-tag toggles apply to both preview and export independently of **Hide HUD**. Recorded containers and server forms are previewed only while following the recorder in first person.
- **Preview Audio** — **Mute**, **Volume**, and **Silent while paused** are saved with the editor layout and never change exported audio. **Silent while paused** is on by default and suppresses world sounds triggered while paused or seeking.

## Keyboard Shortcuts

**Help > Keyboard Shortcuts** lists the current bindings in the desktop editor.

| Shortcut                        | Action                          |
| ------------------------------- | ------------------------------- |
| `Space`                         | Play / pause                    |
| `Home` / `End`                  | Jump to start / end             |
| `Left` / `Right`                | Seek 1 second                   |
| `Ctrl+Left` / `Ctrl+Right`      | Seek 1 tick                     |
| `Up` / `Down`                   | Next / previous edit point      |
| `J` / `L`                       | Slower / faster playback        |
| `-` / `=`                       | Zoom timeline out / in                     |
| `Ctrl+Wheel` / Horizontal wheel | Pan timeline horizontally                  |
| `Alt+Wheel`                     | Zoom timeline around the cursor            |
| `Shift+Wheel`                   | Adjust track height uniformly (0.65x–2.25x)|
| `\`                             | Zoom timeline to fit                       |
| `K`                             | Add a camera keyframe                      |
| `Ctrl+Shift+N`                  | Add a camera track                         |
| `1` / `2` / `3`                 | Switch to camera 1 / 2 / 3                 |
| `I` / `O`                       | Mark the export in / out point             |
| `Delete` / `Backspace`          | Delete the selected item                   |
| `Ctrl+Z` / `Ctrl+Y`             | Undo / redo                                |
| `Ctrl+S`                        | Save the project                           |
| `Ctrl+E`                        | Open the Export inspector page             |
| `Ctrl+Shift+F`                  | Maximize / restore the viewport            |
| `Ctrl+-` / `Ctrl+=`             | Smaller / larger interface (with toast)    |
| `Ctrl+0`                        | Reset the interface scale (with toast)     |
| `Esc` (tap)                     | Close overlay / open native pause menu     |
| `Esc` (hold 0.8 s)              | Exit the replay and save                   |

Keyboard input belongs to the editor while it is open. Hold the left mouse button over the game viewport to drive the observer camera; shortcuts pause while it is held. Bare `Wheel` over the timeline scrolls tracks vertically.

In **Settings**, a continuous UI scale slider (`0.75`–`2.50`, `5%` step) adjusts the interface size directly, while the `Auto` tier is capped at **Large** (`1.5x`) on desktop. `Ctrl+Shift+-` / `Ctrl+Shift+=` / `Ctrl+Shift+0` and numpad equivalents also work for zooming with toast feedback.

A single `Esc` press closes open popups, modals, drawers, or a maximized viewport; otherwise, on desktop it opens the native pause menu immediately (even if keyframes are selected or camera input is captured). During active video export, `Esc` never opens the pause menu. Hold `Esc` (`0.8 s`) on desktop to exit the replay editor and return directly to the main menu (`start_screen`) with the replay browser reopened.

## Experimental Video Export

The export options below apply across Windows and Android; available encoders and container backends vary by platform and device.

Open the inspector's **Export** tab (or press `Ctrl+E`, choose **File > Export...**, or trigger a clip/scene export action). Settings live directly in the inspector **Export** page, and the progress view supports **Pause** / **Resume** and **Cancel Export**:

- **Presets & Range**: Built-in presets (such as 1080p H.264, 4K H.265, Keying ProRes, GIF) and your saved custom presets, plus range selection (active scene enabled clips, In/Out range, or single clip; merged or separate clip outputs; fixed-interval or track-driven timelapse). Use the playhead buttons or `I` / `O` shortcuts to test a short range at 30 FPS first.
- **Output & Format**: Output name, folder (default `mods/playback/exports`), container (**MP4**, **MKV**, **MOV**, **WebM**, **GIF**, or **PNG sequence**), video codec (**H.264**, **H.265**, **AV1**, **VP9**, or **ProRes** where supported by the container), encoder backend (**Auto**, **Software**, or detected **NVIDIA NVENC**, **AMD AMF**, **Intel QSV**, and **Media Foundation** hardware encoders), quality level, resolution, frame rate, SSAA, warm-up frames, and **Hide HUD**.
- **Background & Transparency**: Turn on **Transparent background** on the vanilla renderer (Overworld, camera outside water and lava) when using **PNG sequence**, **ProRes 4444** (MOV/MKV), or **VP9** (WebM). Playback keys out the solid sky at supersampled resolution before downscaling.
- **Audio**: Enable or disable game audio and external audio tracks, choose mono or stereo, and select AAC (default), Opus, or FLAC for supported containers. GIF and PNG sequences write an uncompressed sidecar `.audio.wav` when audio is enabled.
- **Advanced**: Extra renders (default `0`). Extra renders draw each output frame additional times without saving those passes, helping temporal lighting effects settle at the cost of a full render per pass.

Typed numbers take effect immediately and are clamped to their allowed range. Preview volume and mute are independent of all export audio settings.

The exporter renders frames deterministically from replay time rather than recording the screen in real time, using the bundled in-process FFmpeg 8.1.2 libraries on both Windows (`avcodec-62.dll` / `avformat-62.dll` / `swscale-9.dll` / `swresample-6.dll` / `avutil-60.dll`) and Android (statically linked with `x264`, `libvpx`, and `MediaCodec`).

| Backend  | Formats                                     | SSAA       |
| -------- | ------------------------------------------- | ---------- |
| D3D12    | MP4, MKV, MOV, WebM, GIF, PNG sequence      | 1x, 2x, 4x |
| D3D11    | MP4, MKV, MOV, WebM, GIF, PNG sequence      | 1x         |

> [!IMPORTANT]
> Video export is experimental on every backend; the table describes capture capabilities, not a stability guarantee. Prefer standard/Fancy graphics and test a short clip first. Camera regions must exist in the recording: unrecorded terrain cannot be reconstructed. Cross-dimension loading, replay-state preparation, UI stabilization, and renderer warm-up use timeouts, and missing replay data can still prevent the intended scene from rendering. Keep logs if an export shows grid/dither patterns or loading warnings.

For development instructions, see [Building Playback](building.md). Release history is available in the [changelog](../CHANGELOG.md).
