# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.5.1] - 2026-12-30

### Added

- Added free-camera roll and step rotation shortcuts: hold `Q`/`E` to roll continuously (`Alt` for fine speed), press `R` to reset roll, drag horizontally with the right mouse button in the viewport to roll (keeping short right-clicks for the entity menu), and press `Numpad 2`/`4`/`6`/`8` (`Alt` for `5°` steps) or `Alt+Arrows`/`Alt+WASD` to step yaw and pitch. Live roll persists across movement and is captured when adding keyframes, resetting on camera reset or when entering first-person follow.
- Added an optional local control API (disabled by default) with loopback transports, Settings controls, and a companion MCP 2026-07-28 bridge in `tools/playback_mcp/` exposing timeline commands, snapshots, semantic revision tracking, player status flags, load/camera telemetry, and race-free wait predicates.
- Added recorded custom block registration, geometry preloading, and visual synthesis on Android across supported game versions.
- Added Lip `format 4` packaging (`lip.toml`) with the default `android-arm64` `mcmod` variant alongside the Windows targets.

### Changed

- Export settings now enable **Hide HUD** by default; it can still be turned off under **Advanced** in the Export modal.
- Improved compact editor and replay browser responsiveness: eliminated compact tab lag, polished menu labels, header sync, scrolling, and speed presets, clarified the auto preview switch, restored adaptive replay grid columns, removed redundant compact perspective and restore-UI pill overlays, and streamlined the replay browser toolbar and localized editor controls.
- Unified camera, HUD, perspective, simulation, dimension, terrain, packet, and world-identity (`levelId` / `worldDefaultGameType`) policies across Windows and Android, and exposed pending terrain load progress during replay playback.
- Gated replay world cleanup on `LevelListCache` eviction and prevented editor UI overlays from activating inside normal worlds.

### Fixed

- Fixed Android observer camera roll overrides being dropped when rendering free-camera views.
- Fixed Android Mouse-to-Touch layout switches shifting Export and editor cards mid-click by deferring layout reflow until pointer activity finishes.
- Fixed Android placed blocks disappearing during replay when block palette entries use hashed lookups, and skipped individual unresolved block updates instead of dropping the entire batch.
- Fixed missing player armor and elytra during replay by snapshotting armor slots on Android, synthesizing armor equipment packets from recorded armor inventory updates, and accepting empty `1.26.6x` equipment payloads.
- Fixed Android actor walk, posture, riding, and sleeping animations during replay, synced sleeping height offset and cleared third-person fire overlays, treated `ActorDataFlagComponent` as authoritative for replay fire overlays, and clamped particle frame timing to prevent catch-up speed bursts.
- Fixed first-person replay overlays and offhand shield blocking across platforms, keeping the native survival HUD (health, hunger, and hotbar) visible on Android during first-person follow, driving sleep vignettes per render frame, preventing blue-sky rebuilds and GUI flicker on first-person transitions, deferring paused first-person transitions until play, and preserving live inventory deltas.
- Fixed terrain seek recovery and chunk loading on Windows and Android by reading empty client chunk flags directly on Android, only suppressing subchunk requests after indexed admission, deferring unloaded persistent block overrides with retry cooldown, copying missing runtime block NBT `version` tags on Windows, and skipping malformed network NBT compounds.
- Fixed explicit camera selection being overridden during timeline playback and prevented third-person follow from falling back to the free-camera pose.
- Fixed switching out of Spectator mode on Windows and Android leaving preview cameras parked or paused, client level simulation paused (`Level::setSimPaused`), and local-server movement packet filtering (`MovePlayer` / `CorrectPlayerMovePredictionPacket`) active, while resyncing the free-camera pose when returning to Spectator, restoring native perspective controls outside replay sessions, and treating uninitialized Android `gameType` values as unknown (`-1`).
- Fixed recorded container reopening and isolated container packets with synthesized `ItemStackResponse` clears, restricting container keep-open behavior to active container previews.
- Fixed Android replay browser access from the native start menu, `F1` UI recovery, `actorSetNameTag` resolution across all supported versions, per-button mouse ownership across overlay transitions on both platforms, and reliable return-to-start-menu handling when exiting replays.
- Fixed Windows replay environment hook installation and incomplete D3D11 offline export capture passes (`OfflineRenderSubmitD3D11Hook` and `ImGuiRenderer`), and resumed deferred `WM_CLOSE` delivery on hidden Windows host windows.
- Fixed Android `26.30` protocol version handling, duplicate player entries in replays, replay session failure clearing on stop, and `TimeOfDay` explicit linear interpolation.

## [0.5.0] - 2026-12-25

### Added

- Added `26.10.14` SDK support.
- Enabled chat commands in replays and added hide/show visibility commands, perspective policies, `F1` UI hide, unlocked gamemode switching, and persistent block overrides with packet suppression.
- Added a continuous UI scale factor slider (`0.75`–`2.50`, `5%` step) in Settings, `Ctrl+=` / `Ctrl+-` / `Ctrl+0` zoom shortcuts (alongside `Ctrl+Shift+` and numpad equivalents) with toast feedback, and `Shift+Wheel` uniform timeline track height adjustment (`0.65x`–`2.25x`).
- One experimental Android ARM64 package brings desktop replay editing and export to mobile. A movable, collapsible button opens the replay browser and editor over the live world, and Back closes one panel at a time.
- The touch editor includes an adaptive toolbar, a three-position timeline with a compact scrubber, a free-camera joystick, an orbit pad, drag-to-look controls, quick actions, and a tabbed inspector.
- On Android, you can adjust camera roll, fog, and frame alpha and show or hide the first-person hand.
- Observer mode on Android mirrors the recorded player’s skin, hotbar, and game mode.
- Pausing an Android replay freezes particles so they no longer age or disappear while paused.
- Android replays register custom dimensions on supported game versions.
- Android video export now supports MP4, MKV, MOV, WebM, GIF, and PNG sequences with hardware and software encoders, custom output resolutions, and supersampling (SSAA) independent of the device screen size.
- On Android, you can capture and mix game audio for export, preview external audio, and adjust replay preview volume.
- Android now records mod sound effects loaded from memory and plays them back at their original positions in 3D space.
- Android replay editing now supports cross-version persistent chunk, block, and item replay, frozen-frame timeline scrubbing, viewport screen preview, and block raycast targeting.
- Android now includes a touch-friendly in-app file and folder picker for importing replays, choosing external audio, and selecting export directories, system share and folder reveal with clipboard and in-app browser fallback, and automatic config and project saving plus recording pause/resume when the app moves to the background.

### Changed

- Replaced the main-menu replay button icon with a crisp `128×128` camera emblem (`18×18` button inset).
- Refined keyframe markers, unified the bottom timeline range bar, snapped idle pane dividers to single-pixel hairlines, and collapsed the Export coverage indicator into a compact single-line badge when the range is fully covered.
- Capped the `Auto` UI scale tier at `Large` (`1.5x`) on desktop and aligned timeline wheel controls (`Wheel` vertical scroll, `Ctrl+Wheel` / horizontal wheel pan, `Alt+Wheel` anchored zoom, `Shift+Wheel` track height).
- Single-press `Esc` now opens the native `openPauseMenu` directly on desktop (bypassing `PostMessageW`) even when keyframes are selected or camera input is captured, while staying suppressed during active video export; holding `Esc` (`0.8 s`) on desktop or double-tapping Back (`2.0 s`) on Android exits the replay.
- Exiting a replay on both Windows and Android now returns directly to `start_screen` (dismissing both legacy `play_screen` and the OreUI worlds list) and automatically reopens the replay browser.
- Improved replay performance with visibility fast paths, atomic UI/perspective state mirroring, cached DPI, skipped idle session queries, uncapped interactive seek draining, and collapsed streamer mutex locks.
- The main menu now has a square replay button beside the other controls, which keep their original size and centered alignment.
- The compact Android preview no longer goes fullscreen. A Hold button in the upper left pins the raised bottom two-row zoomable timeline clear of the first-person hotbar, moving the directional controls or free camera hides the dock after a short delay, opening the multi-track drawer or modal sheets hides native touch controls, and the tick input bar sits directly above a numeric soft keyboard.
- Export dialogs, the transport bar, and the multi-track header now size their labels to the current language on both desktop and Android, so Chinese and English text stay fully visible.
- Desktop video export and external audio playback no longer require a separate media tool.
- The third-person camera distance slider now accepts typed values above its default slider range for wider framing.
- Moved the desktop camera selector next to the transport tick control and replaced the edit icon on the tick chip with a text label alongside the tick number.
- Refined the Android multi-track header to show a labeled Add Track button and ordered the quick actions as Add Key, Split, and Marker.
- Increased padding and control spacing in the desktop fullscreen floating transport bar.

### Fixed

- Interpolated camera movement now stays smooth across ticks and playback speed changes in replay previews.
- On Android, the recording player’s first-person view now hides the followed entity and restores the native hotbar and, when player attributes were recorded, the survival HUD.
- Guarded replay world deletion against active server teardown (fixing a `0xDEADC0DE` crash) and deleted temporary worlds immediately while syncing the level list cache.
- Retried `Busy` subchunk applies with timeout logging instead of aborting replays on both Windows and Android.
- Seeking, pausing, and freeze tracks now keep the world on the mapped tick, including across dimension changes, and a failed replay world stops instead of continuing in a broken session.
- The compact timeline stays visible when the free camera jumps, the Android preview no longer covers the live world with a viewport matte, and the editor scale follows the game interface scale.
- Replay worlds now open paused at tick zero and stay on the initial snapshot until playback is resumed.
- The desktop editor now uses the selected language as soon as it starts.
- Fixed the desktop top menu bar displaying double divider lines and vertical misalignment between menu items and status text.
- Fixed desktop and timeline icon glyphs sitting misaligned relative to adjacent labels and controls in the transport bar, track headers, and dropdown chips.
- Fixed camera perspective and mode keyframe labels overlapping keyframe markers on the timeline by increasing vertical clearance and aligning labels below each marker.

## [0.4.4-mc26.20] - 2026-12-13

### Added

- Added a World page to the editor inspector that lists the replay's players and entities with search and category filters, lets you hide or show each one individually or show them all again at once, and provides a render filter for players, spectators, hostile mobs, passive mobs, item drops, XP orbs, projectiles, other entities, and particles; hidden entities and filters are saved with the project, can be undone, and apply to both replay preview and export.
- Exports can now be paused and resumed from the export progress panel; elapsed time and the remaining-time estimate leave the paused time out.
- Added an Export page to the editor inspector with built-in and saved export presets, a file size estimate that adjusts to earlier exports, a time estimate once an export has been timed, and default file names made from the world name, date and scene.
- Export now writes MP4, MKV, MOV, WebM, GIF or PNG sequences with H.264, H.265, AV1, VP9 or ProRes, using NVIDIA, AMD, Intel or Media Foundation hardware encoders when the installed GPU driver supports them. Choices that cannot be used on this machine or with the chosen format stay visible but grayed out with the reason.
- World page: a Sky option (Vanilla / Solid color) replaces the sky, sun, moon, stars and clouds with one key color in preview and export, with green, blue, magenta, black and white presets and a custom color. Vanilla renderer, Overworld only.
- Transparent background export: PNG sequence, ProRes 4444 and VP9 WebM keep the sky transparent on the vanilla renderer. The export draws the solid sky itself and keys it out at supersampled resolution before downscaling, so sky edges get partial alpha without a key-colored fringe. The Export page's Background card turns it on, says why it is unavailable (unsupported renderer, non-Overworld dimension, camera underwater, or incompatible format), and shows the current sky and key color with a link to the World page.
- Preview composition guides: toggle rule of thirds, center cross, and safe frame overlays from the preview toolbar.
- Preview viewport right-click menu on entities and blocks to hide entities, follow them, move the camera nearby, locate them in the World page, or copy block coordinates, alongside quick follow and move-camera buttons on World entity rows.
### Changed

- Moved the Player Name Tags and Mob Name Tags toggles from the Preview panel to the new World panel.
- Export settings moved from the export dialog to the inspector's Export page, which the Export tab, `Ctrl+E` and the clip and scene export actions now open with the matching range. The export progress screen shows frames, elapsed and remaining time on one line with pause and cancel buttons.
- PNG sequence exports without a transparent background are written as 24-bit RGB, which makes the files smaller.
- Regrouped the preview toolbar controls and added a three-part editor status bar with a save status indicator and tooltip in the top bar.
- Redesigned the timeline toolbar with playback controls centered beneath the preview, trimmed duplicate toolbar buttons, and added disabled-control tooltips explaining why actions are unavailable.
- The `26.60` build now requires LeviLamina `>=26.60.12 <26.61.0` after switching item-descriptor conversion to the exported SDK symbol.
- Restored the centered solid floating panel style over a translucent backdrop scrim for the Replay Browser so the live game title screen remains visible around the replay list.
- Unified the active button highlight across the timeline tool strip and inspector icon rails with a symmetric centered style, anchored the timeline tool strip to the top without the redundant shortcut badge, and increased scene tab height and padding.
- Unified cross-platform recording, packet replay, camera math, wire encoding, and recording save/rename dialogs into shared core modules used across Windows and Android.

### Fixed

- The followed entity keeps its name in the subject dropdown and pinned row while it is unloaded, instead of showing its raw id.
- Editing roll on a camera keyframe keeps a yaw or pitch value that is still being typed.
- Video export offers the software encoder for every codec before encoder detection has reported, instead of only the PNG encoder.
- Seeking no longer replays a failed block placement from a chunk packet whose successful placements were all replaced by a later chunk.
- Hiding the hotbar during a first-person replay no longer forces the spectator HUD; the observer's own HUD is left as it is.
- Custom mod state recorded before the first replay chunk opens is kept as that chunk's starting state instead of being replayed as a one-shot event, and an in-memory sound that finishes after recording has already stopped is left out of the recording.
- A game packet that arrives without its data is left out of the recording instead of being written as an empty packet, so the packets after it keep their place in the recording.
- Subchunk requests from the game are now read with their dimension, requested count, offsets and center as fixed-width numbers, so a request whose numbers do not fit in a single byte is answered instead of ignored.
- Reading the local dimension id on Android no longer looks in the wrong place: the lookup follows the component pool the same way the game does, and it starts from the player itself rather than eight bytes into it, so a missing component no longer stops the game thread.
- Seeking an Android replay no longer stalls for 30 seconds and then lands on the wrong tick while the local dimension id is still unknown; the recorded dimension is used until a real id can be read.
- Opening a replay world on Android no longer freezes the game on the first frames after the player appears, while the dimension id is not yet available.
- Export frames that fall outside every camera clip now keep the free camera's viewpoint instead of jumping to wherever the player was parked by the last scrub.
- Fixed local singleplayer recording forwarding integrated server chunk loads into client chunk tracking.
### Fixed

- Video export now waits for visible terrain to finish loading and skips chunk fade-in so chunks no longer appear empty or pop into view in the opening frames.
- Fixed a crash when scrubbing the replay timeline or right-clicking the viewport with a custom third-person block-colliding camera active.
- Campfire smoke, torch and candle flames, end rod sparkles, drips, portal particles, and other continuous block particles now keep appearing after seeking on the timeline instead of stopping for the rest of the session.
- MP4 exports with audio now keep their index at the start of the file after the audio is added, so they start playing right away when streamed or opened before fully loading.
- A video export with audio no longer deletes the audio WAV kept next to an earlier PNG sequence or GIF export of the same name; new exports pick a name that none of the earlier outputs use.
- Cancelled or failed video exports no longer leave their audio WAV file behind.
- Right-clicking a long clip on the timeline opens its menu at the cursor at its usual width instead of as wide as the clip.
- Esc closes the open context menu or popup in the editor, one per press, without also clearing the selection.
- Editor timeline: the playhead time badge shows a small marker flag when a marker sits at the playhead, so a marker just added with Add Marker no longer looks missing behind the badge.
- Following a player in third-person preview no longer shows the hotbar.
- The editor playhead now returns to its pre-export position after an export finishes or is cancelled instead of jumping to the out point.
- Exporting without camera keyframes now matches the preview camera's field of view instead of narrowing to 70 degrees.
- Report the active export camera mode, followed actor, HUD visibility, and running export state accurately through the compatibility API during video export.
- Video exports no longer fail camera verification or stall frames when third-party camera mods tilt the view with banking, recoil, shake, or camera-bone animations.
- Reloading a replay at the current tick after toggling server resource packs now automatically returns past the Play menu and reopens the replay at the saved tick instead of getting stuck on the Play menu.
- Replays that enter custom add-on dimensions now transition into and render those dimensions instead of failing at the portal.
- Auto UI scale now defaults to Huge (175%) on displays 1300px tall or larger (1440p, 1600p, and 4K) so high-resolution screens open at a comfortable default size.
- Leaving a world on Android while recording or holding a pending recording now automatically saves the `.playback` archive before clearing world state.
- Finishing a recording on Android now opens the save/rename prompt reliably without getting dismissed on the first frame.
- Android start screen and overlay panels now span the full display height rather than clamping to half the screen.
- Android replay camera hooks now update camera position, forward vector, and field of view cleanly without single-frame jitter when previewing or scrubbing.
- Recorded local players, remote players, and entities in Android replays now spawn, display skins, and move cleanly with consistent eye/feet height and chunk-rollover snapshot ordering.
- Touch free-camera virtual thumbstick and altitude controls now appear across all touch layout classes and work alongside simultaneous multi-touch viewport look dragging.

## [0.4.3-mc26.20] - 2026-12-04

### Added

- Synced third-party mod HUD overlays with first-person replay follow and export visibility, showing them when following a non-spectator player in first person with the hotbar enabled and hiding them in free camera, camera paths, third-person follow, and HUD-hidden exports.
- Recorded and replayed in-memory mod sound effects (such as custom weapon and voice clips) during both live playback and offline video export, embedding deduplicated audio data inside the replay file so replays play with full audio even without the originating mod installed.
- Added a versioned, zero-dependency C ABI compatibility header and exported API table so third-party mods can query Playback's live, recording, replay, export, camera, HUD, and clock state lock-free at runtime without linking against Playback, and record or replay custom mod state and event data natively inside replay files with automatic chunk-boundary state baselines and late-join catch-up.
- Attenuated non-spatial in-memory mod sound effects by distance to the recorded player when viewing from a free camera, camera path, or third-person view.
- Added a configurable `ignoredCustomPackets` list in `mods/playback/editor-layout.json` to skip recording and replaying selected third-party custom runtime packets by packet name, `name@version`, or hex runtime ID.
- Added a persistent recording indicator position setting (`top_right`, `top_left`, or `hidden`) accessible from the Replay Browser settings menu, the Editor settings page, `mods/playback/editor-layout.json`, and `/record indicator`.
- Added configurable Player Name Tags and Mob Name Tags toggles in the editor Preview panel (persisted in `mods/playback/editor-layout.json`) to show or hide entity name tags during both replay preview and export independently of the export Hide HUD option.

### Changed

- Suspended background world simulation on the local replay world's integrated server after joining while preserving login, dimension changes, observer chunk tracking, and clean world exit.
- Significantly sped up backward and timeline seeking, including seeks that cross a dimension change, while coalescing rapid arrow-key jumps, timeline ruler scrubbing, and export range bar drags to avoid redundant world reloads and playback hitches.

### Removed

- Removed the built-in OptiPiston bridge and its inspector settings card; external mods now consume replay clock, partial tick, and seek generation directly through the compatibility state query.

### Fixed

- Worlds recorded with Always Day or a locked daylight cycle now stay frozen at their recorded time of day during replay instead of advancing.
- Add-on entity animations targeting the recorded player and custom actor properties across multiple entity types now play back accurately during replay.
- First-person add-on item and hand animations, held attachables, and movement-driven entity animations now play accurately across first-person, third-person, and free-camera replay views.
- Mob walking limb swing, walk-distance queries, airborne and on-ground animations, and stationary mob animations now play back accurately across normal playback, slow motion, pause, and timeline seeks.
- Placed or broken blocks, buildings, and block entities now reliably revert when seeking backward on the timeline, including blocks built in previously empty air subchunks.
- Replay preview no longer pauses briefly whenever the recorded player enters new chunks, and the first-person view no longer jumps forward after those pauses.
- Replays now accurately preserve the live weather state at recording start as well as weather intensity and fog changes during playback and timeline seeks, including when weather was changed in the world before starting a recording.
- Free-camera positioning after cross-dimension seeks, teleporting to the recorded player, or leaving first-person follow now places the camera clear of the recorded player instead of inside their head, preventing proximity-dithered player model artifacts from covering the viewport.
- Camera track previews and rolled exports no longer jump one block forward or shift entities relative to terrain when playback starts.

## [0.4.2-mc26.20] - 2026-11-27

### Added

- Expanded the replay editor's undo and redo history to 256 steps, with the Edit menu displaying the next action name and a History submenu to jump across up to 20 recent undo or redo steps at once.
- Added undo and redo buttons with action tooltips to the timeline toolbar, a bottom viewport toast showing each undo or redo step, and key-repeat support when holding the undo or redo shortcuts.
- Saving an editor project now keeps a `.pbproj.old` backup of the previous file and automatically recovers from it if the primary project file fails to load.
- Added an on-demand Speed track from the timeline `+` menu for continuous speed ramps (`0.01x` to `32x`) with a logarithmic curve and shaded acceleration/deceleration regions, supporting eight interpolation modes with draggable cubic Bezier handles, real-time speed-ramped preview, integrated export frame timing, and full undo/redo and project persistence.
- Added an on-demand Freeze track that can be added and removed from the timeline `+` menu to freeze and unfreeze world time with a configurable 0–10 tick slowdown easing curve, keeping camera motion active while pausing world and entity animations in both live preview and offline export, automatically muting audio while frozen and seamlessly resuming after unfreezing, with full undo/redo and project persistence.
- Added an on-demand Timelapse track that can be added and removed from the timeline `+` menu to map replay intervals to target output timestamps via keyframes, automatically computing segment output duration and effective speed while highlighting single-keyframe or non-increasing invalid segments, with multi-format duration input and quick presets, real-time high-speed preview with audio muted during active segments, explicit priority overriding the Speed track and fixed-interval export timelapse, and full undo/redo and project persistence.
- Added on-demand multi-track Audio tracks from the timeline `+` menu to import WAV and FFmpeg-decoded external audio files via a native file picker, rendering mirrored peak waveforms mapped to output duration across speed and timelapse edits, supporting trim start offset, duration trimming, volume, mute, drag editing, real-time synchronized playback, and mixing with game audio or exporting independently into video files and sidecar WAVs (remaining available even during fixed-interval timelapse exports), with full undo/redo and project persistence.
- Added on-demand Time of Day and Weather tracks from the timeline `+` menu alongside per-scene World Environment overrides (fixed daytime override and five-mode weather override: Clear, Overcast, Rain, Snow, and Thunder) in the Preview page. The Time of Day track animates sky time across multiple day-night cycles with interpolation curves and cubic Bezier handles, while the Weather track switches discrete color-coded weather segments along the timeline; both take priority over per-scene overrides and apply consistently across biomes in paused preview, live playback, and offline export, with full undo/redo and project persistence.
- Improved timeline start/end frame navigation with two-stage `Home` / `End` jumping (stopping at export In/Out points before jumping to the start or end), `Shift+I` / `Shift+O` shortcuts, `Up` / `Down` adjacent edit-point stepping, an interactive Export In/Out capsule control in the transport bar, clickable ruler brackets with context menus, Export page and dialog quick-jump buttons, and a track-side navigation help icon.
- Added a live-target searchable subject picker directly in the camera keyframe inspector for first-person, third-person, and Look at entity (`Aim`) keyframes.
- Added an option to disable server resource packs when opening replays (available in both the Replay Browser settings menu and the editor Settings page, persisted across sessions) together with a Reload at Current Tick action to reopen the active replay in place.
- Added a Box Select tool (`B`, also triggered via `Alt+drag` or dragging across full or fixed clips in Select mode) to marquee-select keyframes and clip cuts across tracks, with `Delete` removing selected keyframes, healing split seams, and restoring cut gaps in a single undoable step.

### Changed

- Unified playback speed control into the on-demand Speed track (replacing per-clip speed controls on camera clips and updating the camera keyframe option to Ignore Speed Track), and updated the export inspector to show the actual output duration and frame count after applying the speed curve.
- Consolidated audio controls into the audio layer by removing the redundant mute toggle from camera clips, and separated game audio capture and external audio track mixing into independent export audio settings.
- Changed the `K` keyframe shortcut to match the active preview perspective (`1P`, `3P`, or Free) by default, supporting interactive third-person orbiting (drag to orbit, scroll to zoom, middle-click to reset) with smooth spherical interpolation around the focused entity, while keeping a Shortcut Keyframe Lens option on the Settings page to always insert Free Camera keyframes.
- Redesigned the right inspector with modular cards, semantic action button tiers (read-only, create, overwrite, and bottom-isolated delete), inline header switches, Look-At override indicators, multi-keyframe scope badges, disabled states for no-op controls (untouched full-range clip reset, sole camera deletion, seek-here when already on the target tick, and locked or unhealable cut actions), concise "Cut Point" and "Delete Selected Cuts" wording, and a calm neutral Settings page, while automatically switching to the Selection page (resetting scroll position and stale edit drafts) when adding keyframes or selecting timeline tracks and cameras.
- Unified the transport Export In and Out `[` and `]` buttons into a monochrome style matching adjacent transport controls with tighter spacing, placed the track search field ahead of the `+` button in the sidebar header and moved the Snap Magnet toggle beside Reset Zoom in the top transport utility cluster, disabled no-op transport and timeline actions (boundary seeks, unsplittable playhead positions, undeletable selections, 100% zoom reset, and untouched full-range clip resets), and updated camera tracks to render dashed baselines and static or held spans alongside solid animated interpolation spans, a crisp dark seam groove between adjacent clips, and a narrow rounded border-only cut-seam highlight.

### Fixed

- The replay browser, editor overlay, export progress screen, and frame capture now remain visible without hanging when third-party overlays or capture tools (such as RTSS) hook, patch, or bypass DXGI swap-chain presentation and resizing.
- Held weapons and attachables (such as bows, crossbows, and tridents) now stay attached to the player's hand across skin loads and mid-replay skin swaps, remain visible alongside the player's arm in first-person follow for persona skins, and continue updating on the recorded player while following someone else.
- Player skins (including custom skins and other players' skins captured in snapshots) now stay intact during offline replay even when "Only Allow Trusted Skins" is enabled.
- Players gliding with an elytra now tilt horizontally along their flight path with spread wings during replay and timeline seeks instead of remaining upright.
- Undoing back to the saved state now clears the unsaved indicator in the status bar instead of leaving the project marked as dirty.
- Undoing or redoing edits made in another scene now switches back to that scene and clears stale timeline selections, and dragging a clip's speed slider now records a single history entry on release instead of pushing one per frame.
- Dropped item entities no longer disappear during high-speed timelapse playback or seeking.
- Replays recorded in worlds with the daylight cycle disabled now keep their recorded sun and moon time stationary during preview and export instead of advancing automatically.
- Dropped items and non-player entities captured in snapshots or spawned mid-recording now appear at their current positions and orientations instead of resetting to where they originally spawned.
- Players and entities riding boats, minecarts, horses, and other vehicles now stay synchronized with their vehicle across mid-recording snapshots, playback, and first-person or third-person follow cameras without jittering or drifting.
- Adding or pasting keyframes, splitting or trimming clips, toggling clip export inclusion, and showing the selected camera in the viewport now consistently target the selected non-topmost camera track when clicking a clip, keyframe, or cut seam on that track, and no longer silently fall back to another camera track when the selected camera track is locked.

## [0.4.1-mc26.20] - 2026-11-22

### Added

- Added a horizontal scene bar above the timeline for adding, duplicating, renaming, reordering, switching and deleting independent scenes, each with its own camera tracks, markers and export range. Clips and keyframes are edited directly on each camera track, where higher tracks cover lower tracks across active clips and uncover them across gaps; a left tool strip provides Select (`V`), Razor (`C`) and Pen (`P`) tools, and clips default to the full replay and can be split (`Ctrl+B`, `Ctrl+K` or Razor), trimmed (`Alt+[`, `Alt+]` or edge drag), moved within free gaps, renamed, muted, locked, toggled for export directly on the timeline (`Shift+E`), or deleted without shifting later clips.
- Clips support playback speeds from `0.05x` to `32x` in both preview and export, with muted clips silencing preview and exported audio. Interpolated camera keyframes can enable Ignore clip speed to keep 1x camera motion across sped-up or slowed-down clips, marked with a `1x` badge on the timeline.
- Video export can render the active scene (enabled clips, in/out range, or a single clip) or batch-export multiple selected scenes sequentially, with an option to merge multiple enabled clips into one video or export them as separate videos, cutting cleanly across gaps and disabled clips.
- Video export includes a Timelapse mode that samples the replay at fixed real-time intervals (50 ms to 3,600,000 ms, with presets and custom input) while disabling audio export.
- Camera tracks can be reordered to change their priority. Drag a track in the timeline's track list, or use Move to top, Raise priority, Lower priority and Move to bottom in its right-click menu. Where tracks overlap, the track higher in the list plays, in preview and in export. Reordering can be undone and is saved with the project.
- Third-person keyframes can now enable Custom orbit / interpolate (`3P+`) to smoothly interpolate distance, anchor offset, yaw, pitch, roll and FOV around a subject using any interpolation curve (and Ignore clip speed), with options to follow the subject's rotation, clip against blocks, and capture or jump to the current free-camera view; existing fixed third-person keyframes stay unchanged.
- Interpolated free-camera keyframes can enable Look at entity (`Aim`) to keep yaw and pitch aimed at a chosen player, mob or non-mob entity (with vertical offset, smooth blending across target or free transitions, and viewport right-click assignment), and the entity picker now also lists non-mob entities such as boats, minecarts and projectiles in a collapsible section.

### Changed

- Refined the replay editor's right inspector and status bar with consistent inner padding, bordered inputs and checkboxes, styled primary/secondary/destructive action buttons with icons, responsive paired actions and two-column toggle grids, proportional clip speed chips, and aligned multi-axis keyframe inputs.
- Replaced the first-person and third-person camera track types with a lens mode on each keyframe: interpolated, first person or third person. A keyframe applies until the next keyframe on its track, and a person keyframe keeps its subject across dimension changes until the replay ends. The timeline marks each mode with its own keyframe shape and a `1P` or `3P` bar, the inspector and the keyframe menu change the mode of one or several keyframes, and the "+" button adds a camera track directly. When person keyframes are selected, the inspector can change the subject for all of them at once, and players or nearby mobs can be chosen from the searchable subject picker in the viewport and inspector as well as by right-clicking them in the viewport.

### Fixed

- The free camera no longer freezes in a replay while the recording held the player's input locked, such as with `/inputpermission` or a cutscene add-on, and no longer snaps back to positions the server corrected the recording player to. The recording player's input-permission and movement-correction packets are no longer recorded or applied to the replay viewer.
- Recorded player positions and replay player lists no longer drop players during respawn or when another entity reuses their runtime ID.
- Piston animations now stay aligned when camera tracks or cuts move the view across long distances during preview and export.
- First-person camera views no longer jitter or clip into nearby blocks from integrated-server movement corrections.
- First-person follow for other players now lowers the camera while crawling or gliding, and hides entities riding the followed player.
- Burning entities in replays show their fire on their bodies instead of floating above or beside them. Replay entities' bounding boxes now follow their current and interpolated poses, so fire overlays, culling, and viewport entity picking stay aligned with where entities are drawn.
- Opening a replay from a world with custom blocks that use custom components no longer crashes.
- A keyframe's roll now shows in the editor preview, both while paused and while playing. Before, only the export applied it.
- Moving the free camera in the replay editor no longer slows down after adding keyframes, pausing a camera preview, or jumping to a keyframe or player.
- Fixed missing chunks and stalled terrain loading when recording or scrubbing across repeated dimension transitions.
- Fixed free-camera lockups and backward-seek crashes when scrubbing across villager trade, mount equipment, or other previewed screens.

## [0.4.0-mc26.20] - 2026-11-15

### Added

- Added first-person follow for the recorded player, with teleport and follow actions in the camera menu. The view uses the recorded camera offset and rendered FOV (including the spyglass), the recorded HUD (inventory, armor, offhand, selected slot, health, hunger, experience and game mode), held maps, view bobbing, hand sway, the nether portal warp and the bed view with its fade to black while sleeping. Recorded container screens are previewed while following.
- Other recorded players and any entity can be followed in first person, from the subject picker or the viewport's right-click and nearby entities menus. When the subject leaves the server, or an entity stays gone, the view returns to the recorder.
- Video export can render first-person video from the chosen subject, with the subject's arm and held item and without its model.
- Video export now captures optional mono or stereo game audio: AAC, Opus or FLAC in MP4, or an uncompressed sidecar `.audio.wav` for PNG sequences. AAC and Opus offer 128, 192, 256 or 320 kbps; AAC is the default. The game's sound output is restored when the export ends.
- Recordings now embed the server's downloaded resource packs and mount them on playback, so server textures and models show anywhere. Extracted packs are cached for the three most recent replays. `record.embedServerPacks` in the config turns this off.
- The local player's view can be recorded between ticks with `/record rate` (20 to 120 samples per second; 20 records once per tick, the default). Replay uses those samples instead of a straight line between ticks. The starting rate comes from `record.localPlayerUpdatesPerSecond` in the config; `/record rate` changes it until the game restarts.
- Camera keyframes are now applied to the preview while the replay is paused.
- Added first-person and third-person camera tracks next to keyframe tracks. A person track views a replay player from its first key to its last, and each key picks the player from the inspector's searchable list. Where tracks overlap, the highest track in the list plays, in preview and in export. The viewport camera chip names the track that is playing.
- Added a searchable player list for choosing which player to follow in the viewport.
- Added right-click menus for keyframes, empty lanes, track headers and the ruler on the timeline.
- Tapping Shift on its own while following a player now stops following.
- Added a third-person follow view, toggled with F5 while following a player. A sleeping subject still shows its first-person bed view.
- Camera tracks can be renamed, locked and cleared from their right-click menu, and a keyframe's menu can move the free camera to its pose.
- Added multi-select for keyframes: Ctrl+click, box select on empty canvas and Ctrl+A. Selected keyframes move, delete, copy, paste and change interpolation together.
- Holding Shift while dragging snaps to keyframes, markers, segment edges, the playhead and the export range.
- Markers can be added with M or from the ruler menu, dragged, renamed and deleted. `[` and `]` jump between them.
- Added recording controls to the small icon row of the pause menu: start or resume, pause, finish and cancel.
- Finishing a recording shows a save dialog with a name input that defaults to the timestamp, plus save and delete actions. Deleting and cancelling ask for confirmation first. Escape cannot dismiss the save dialog, so a finished recording cannot be dropped by accident. Starting a new recording while one is still waiting for a name saves it under its timestamp name first.
- Added a top-right recording indicator that shows the recording state and elapsed time. `/record indicator [on|off]` shows or hides it. It never appears in replays, the editor, exported videos or recording thumbnails.
- The inspector has a Preview page for choosing which HUD elements a replay shows: chat, boss bar, title text, scoreboard, action bar and hotbar. Only the hotbar is on by default; the choices are saved and also apply to exported video. The export dialog's Hide HUD option leaves the whole HUD out of an export.
- The inspector's Preview page has audio controls for the editor preview: mute, volume, and Silent while paused, which keeps sounds triggered while the replay is paused or seeking from playing. They are saved and do not affect exported audio.

### Changed

- The camera path overlay and the paused camera glyph only show for keyframe tracks.
- The camera switch track was removed, and its data in earlier editor projects is dropped.
- Replays recorded before `v0.4.0` are no longer supported and must be recorded again. Older archives may not be detected as incompatible; back up recordings and projects before upgrading. No migration is provided.
- Dropdowns, popups and context menus in the editor now open under the control that opened them, with menu padding.
- Recording snapshots reuse unchanged chunk columns and serialize changed columns on background threads to reduce game stalls.
- Seeking in a replay now catches up faster by loading the world in merged chunk batches.
- Exports now always run a client tick as soon as they ask for one instead of waiting for the game's 20 Hz timer, which the experimental Accelerate client option used to turn on. The option is removed.
- Exports on DirectX 12 now draw a frame once instead of two or more times, which shortens them; a frame is only drawn again while the replay is still preparing the next one. Ray-traced lighting therefore adapts about once per exported frame, so how quickly it follows a change such as the time of day no longer depends on how fast the export happens to run.
- The export setting Convergence frames is now called Extra renders, which is what it does: each frame is rendered that many more times before it is saved. What it does and its default of 0 are unchanged.
- The export dialog now has General, Video, Audio and Advanced pages. Export buttons stay visible on every page; the summary includes encoder settings and hides first on short windows before the settings page scrolls.

### Fixed

- Recordings remain playable when the server switches dimensions again before the new world finishes loading. Stopping during that transition keeps the portion already recorded.
- Terrain stays visible in continuous previews and video exports after rapid dimension changes.
- Replays from servers with custom items now record the server's item registry and apply it on playback, so recorded item ids resolve to the server's items.
- Fixed a freeze when chunk draining re-entered the level join while recording.
- Particles are rebuilt after a seek.
- Recorded container screens stay open across seeks and exports, and the inventory screen is no longer previewed.
- Fixed a dimension loading screen that could stay up forever during export.
- First-person follow now shows the followed player's arm swing and item-use animation, such as eating.
- Players whose skin the server withheld are no longer dropped from the replay: snapshots fall back to the skin the player is rendered with, and player-list entries that still have none get the default skin.
- Fixed custom block registration running twice when both replay-world hooks fired at once; blocks the client already has are no longer registered again.
- Recorded entities no longer raise the game's runtime-id allocator, which could make the game discard the real local player.
- Recordings now keep the recording player's own predicted sounds, such as hitting blocks, landing and strong attacks, so replays and exported audio no longer miss them.
- Recordings now keep the sounds the client plays for every entity itself, such as footsteps, jumping, mob calls and wing flaps, and replays mute the copies the game regenerates, so replays and exported audio match what was heard and nothing plays twice.
- Fixed item pickups, mob hurt and death sounds, and other entity and block events playing twice in replays. Each packet the client handles is now recorded once, as it was received.
- Fixed a crash when quitting the game after the replay editor had been opened or while a video export was running.
- Fixed the free camera's FOV widening while a followed first-person player sprinted. Following a player now only copies the attributes the HUD shows.
- Recorded server forms no longer trap the free camera. Containers and forms are previewed only while following the recorder in first person; seeks restore their recorded state and switching away closes the preview. Other server response screens are not opened.
- First-person follow now shows the flames on screen while the followed player is burning.
- Ray tracing and Vibrant Visuals exports now time auto exposure and other time-driven effects on the replay instead of on how long each frame took to render, so exported brightness adapts at the same pace as in the replay.
- Exports now repeat the renderer warm-up after the replay changes dimension, so the first frames in the new dimension are no longer captured while auto exposure is still adapting.
- Ray tracing exports of the same replay no longer differ in brightness for a few seconds after the lighting changes, such as after a time change. The game now draws on every frame it sends to the renderer during an export.
- Exports now time interface animations, such as a chat message leaving the HUD, on the replay instead of on how long the export took, so a message stays on screen for the same length of video in every export.
- Exports now run particles, the held item's equip animation, the sky, cloud and rain transitions and HUD timers such as the item name on the replay instead of on how long the export took, so they move at the same speed in the video as in the replay.
- Recordings now take the snapshot of a new dimension once the player has finished loading it, including the short gap before the loading screen appears, so replays and exports show the terrain the player first saw right after a dimension change instead of an empty world that fills in over the next second or two. Replays recorded earlier are unchanged.
- Exports without a camera track keep their fixed 70 degree field of view after a dimension change instead of switching to the player's field of view setting for the rest of the video.
- Replays and exports of the End no longer show a second ender dragon and boss bar that the replay world spawned on its own, and no longer drop a recorded entity that shared its id.
- Replay worlds now use the recorded world's seed instead of choosing a new one.
- Replays and exports now preserve the recorded biomes when returning to a dimension, keeping the sky and water colors consistent with the recording.
- Closing the game from a replay now waits for its temporary world to close and be removed, including when an export is in progress.
- The replay list's selection summary separates the file count and the total size with a middle dot instead of a garbled character.
- Editor dialogs and menus stay inside the game window at any size. The keyboard shortcut sheet and message dialogs stay centred when the window is resized, the shortcut sheet switches to two columns or scrolls on a short window, menus too long for the window scroll, and long tooltips wrap. On a narrow window the replay list toolbar shrinks the search box first, then drops the import and sort labels and finally the title.
- Numbers typed into the export dialog take effect at once, without pressing Enter, so starting the export straight after typing uses them. Out-of-range values are clamped as they are typed.

## [0.3.3-mc26.20] - 2026-10-11

### Added

- Added encode speed (Quality, Fast, Fastest) and CRF settings for MP4 export under Advanced. They map to the libx264 `medium`, `veryfast` and `ultrafast` presets and `-crf`; the defaults match the previous fixed `medium` / CRF 18.
- Added an experimental Accelerate client option under Advanced that hands out client ticks as soon as an export asks for one instead of waiting for the game's 20 Hz timer. It is off by default.

### Changed

- Regrouped the export dialog into output, timeline and capture sections plus a collapsible Advanced section that keeps the dialog height and scrolls instead of growing.
- Export frames whose scene misses the capture are now re-rendered as soon as the miss is detected instead of after a timeout, making exports several times faster.
- Splitters and the timeline zoom bar now show an open or closed hand cursor, and splitters highlight while hovered or dragged.
- Restyled the timeline zoom bar with ring handles and a thin grey bar.
- Delete, rename and error prompts in the replay list and editor now share one dialog style.
- The selected replay in the replay list is tinted with the accent colour and outlined, so it is easy to tell from hover.
- Raised the export convergence frame limit from 240 to 1000.
- Moved the export convergence frame count into the Advanced section and made it default to 0 on every renderer, including ray tracing.
- Opening the Advanced section of the export dialog now scrolls it into view.

### Fixed

- Fixed long exports slowing down and GPU usage dropping after about 15 minutes without input. The game's Eco Mode is now switched off while an export runs and restored afterwards, including when the export fails with an error or the game is killed mid-export (restored on the next launch).
- Pinned the replay world time before every render pass of an export frame, so the level clock cannot drift between passes.
- Fixed the export progress UI blurring when the export resolution is below the window size; it now draws on its own layer at the window resolution.
- Fixed the replay list flashing and reloading every thumbnail when a replay is deleted.
- Fixed the selected replay's highlight flickering in the replay list.

## [0.3.2-mc26.20] - 2026-10-01

### Added

- Added a 4x supersampling tier to video export. Tiers whose supersampled render size does not fit are disabled for the chosen resolution.
- Added a convergence frame count to the export settings. Each frame is rendered without a capture until the ray-traced denoiser settles, removing green and yellow streaks from exported skies; it defaults to 8 with ray tracing active and 0 otherwise.
- Added support for the separate OptiPiston mod: when it is installed, Playback drives its piston animation from the replay clock, with its settings in the inspector.

### Changed

- Exports now use the chosen name verbatim as the output file name instead of rewriting it into a folder with a parameter suffix. Existing files get a numbered suffix, and the default name is a timestamp.
- Refined the export settings and progress dialogs: a fixed height that fits 1080p without a scrollbar, clearer hints and timecodes, and a translucent progress overlay with a pill-shaped cancel button.
- Supersampled captures are now downsampled on the GPU, so readback stays at the output size; frames are normalized and encoded in separate stages, and captured pixel buffers are reused.
- The replay browser now loads thumbnails on demand with bounded caches.
- Kept the configuration version, recording-file snapshot context version, and project format version at `1`; existing `v0.3.1` archives and projects remain compatible.

### Fixed

- Fixed the export cancel button not responding to the mouse while an export runs.
- Kept the renderer drawing while an export waits, so the render clock keeps advancing instead of stalling the export.
- Preserved completed offline frame samples so they are not discarded before capture.
- Preserved the recorded local player's original name and recovered legacy synthetic names from the matching player-list entry when available.
- Remapped local-player snapshot links along with the player's unique ID, runtime ID, and UUID.
- Hid camera paths and markers while the game HUD is covered by loading, progress, or menu screens, and restored them when the HUD returns.

## [0.3.1-mc26.40] - 2026-09-19

> Separate MC 26.40 prerelease; hotfix updated September 20, 2026. These notes describe that release line, not code changes in this branch. Reinstall the same release to update; existing MC 26.40 recordings need no re-recording or format conversion for these fixes.

### Fixed

- Fixed recorded players standing still by restoring entity-id registration and remapping the local-player snapshot's abilities and entity links.
- Fixed replay disconnections caused by teleport movement packets missing required teleport data.
- Fixed backward seeks stalling on previously loaded terrain by allowing native chunk replacement with recorded data.
- Preserved original player names and restored affected existing names from the recorded player list when available.

## [0.3.1-mc26.20] - 2026-09-17

### Added

- Added a camera-path overlay in the viewport. Camera tracks are drawn as splines with keyframe markers, clipped against the near plane so the path stays anchored to the rendered view.
- Added selectable UI scale tiers for the editor, applied without re-rasterising glyphs.
- Added direct playback-speed selection in the transport, snapped to the same speed ladder the keyboard shortcuts step through.
- Added an export-range marker on the timeline, with `I` and `O` to set its bounds and `Space` to toggle play/pause.
- Added `Ctrl+Shift+N` to create a camera track and `1`, `2`, `3` to switch to the first three cameras, which also drives the viewport preview.
- Added `Ctrl+Shift+-`, `Ctrl+Shift+=`, and `Ctrl+Shift+0` to step and reset the interface scale.
- Added `Alt+Wheel` to zoom the timeline around the cursor.
- Added a keyboard shortcut reference to the getting-started guide.

### Changed

- Rebuilt the editor layout around a centred transport, with reworked timeline rows, details panel, status bar, and menu bar.
- Aligned timeline and toolbar icons optically rather than on their glyph boxes.
- Moved timeline zoom to `-` and `=`, zoom-to-fit to `\`, and playback speed to `J` and `L`, matching common video editors. `Shift+Wheel` no longer zooms.
- Made `K` add a keyframe to the first usable camera track when nothing is selected instead of doing nothing.
- Kept the configuration version, recording-file snapshot context version, and project format version at `1`; `v0.3.0-mc26.20` archives and projects remain compatible.

### Removed

- Removed the scene inspector page and the property search box; neither affected the replay or the export.
- Removed the world-actor segment speed slider, command, and action. Segment speed had no export path, so it never changed playback; the serialised field stays because splitting a segment derives its source tick from it.

### Fixed

- Fixed replays losing a dimension boundary when the recorder rotated the chunk instead of leaving a packet on the timeline; boundaries are now derived from the snapshot contexts.
- Fixed columns without complete subchunk coverage being injected, which could leave partially built terrain.
- Fixed clicks on viewport overlays reaching the game camera.
- Fixed recordings being cancelled when the player changed dimensions.
- Fixed block updates storing runtime-only network IDs instead of portable block network IDs.
- Fixed entity name tags not updating during replay by recording actor-data packets.
- Fixed entities jittering during preview playback. Recorded poses are now interpolated on preview frames as well as during export, and are sampled one tick behind the camera so the pose history is actually interpolated instead of snapping to its end.
- Fixed one missing or incomplete entity cancelling pose interpolation for the whole frame, and left passenger positions to their vehicle so riders no longer fight the mount.
- Fixed camera-path overlays being sampled across dimension boundaries, which spent work on points that were discarded at draw time.
- Fixed a plain click on a timeline keyframe nudging it; any horizontal movement is now required before a drag begins, so a click only seeks.
- Fixed players not loading in the replay when a server withheld skin data for any one of them. A single entry without a skin discarded the whole player list; that entry is now skipped and the rest of the list still spawns.

## [0.3.0-mc26.20] - 2026-09-08

### Added

- Added persistent editor projects. Editing state is saved to `<dataDir>/projects/<replay>.pbproj` on Ctrl+S, from the menu, every 30 seconds, and when the editor closes; the replay file remains authoritative for the timeline duration.
- Added replay of server custom blocks. Block types recorded in the StartGame packet are registered when the replay world loads and rendered with their recorded geometry and materials.
- Added resolution of custom dimensions by their recorded name, so replays can reconstruct dimensions whose ids are not vanilla.
- Added the recording game version to replay metadata. The replay browser refuses to open files recorded on a different Minecraft version and shows both versions.

### Changed

- Made keyboard input UI-exclusive while the editor is open unless the left mouse button is held over the game viewport. Escape no longer reaches the game; holding it for 0.8 s exits the editor and saves the project.
- Kept the editor hidden until the replay world is joined and ready, so loading, resource-pack download, and sign-in screens are no longer covered.
- Cut seek time roughly in half by draining chunk injection inline during catch-up and reusing already-applied snapshot columns.
- Downgraded project save/load, keyframe capture, and custom block registration logs to debug.
- Kept the configuration version, recording-file snapshot context version, and new project format version at `1`; complete `v0.2.1-mc26.20` archives remain compatible and require no conversion.
- Documented that Vibrant Visuals is not supported yet; recording, replay, and export are only validated with the standard renderer.
- Documented that `0.2.0` was skipped on the MC 26.20 line because video export stalled on that runtime, and that `0.2.1` is published for both runtimes.

### Fixed

- Fixed replays recorded by a newer build failing outright when a configuration packet had an unknown lifecycle; such packets are now skipped with a warning.
- Fixed Ctrl shortcuts such as undo/redo never triggering because ImGui modifier state was not submitted.
- Fixed the camera preview keeping a stale cached pose after a camera track was toggled.
- Fixed timeline wheel-zoom anchoring to the wrong tick when the cursor was outside the canvas.
- Fixed the property search box discarding typed text every frame.
- Fixed a rewind keeping stale player-list skins instead of re-registering them.

## [0.2.1-mc26.20] - 2026-08-27

### Changed

- Reworked export capture around the RenderDragon scene target and semantic world-submission detection instead of the swap-chain UI target and a draw-count threshold.
- Polished editor and replay-browser scrolling, timeline routing, selection feedback, icon alignment, compact controls, animations, and bilingual labels.
- Preserved the release tag during CI builds so packaged manifests carry the published version.
- Kept the configuration version and recording-file snapshot context version at `1`; complete `v0.2.0-mc26.20` archives remain compatible and require no conversion.

### Removed

- Removed unreachable legacy clip, track, transition, clipboard, menu, hint-bar, curve-editor, and entity-render-hook code.
- Removed periodic camera, entity-pose, and graphics-capture diagnostics from normal rendering and export paths.

### Fixed

- Fixed D3D12 exports capturing the UI composition target, which could produce uniform sky-color frames or include the export overlay instead of the world scene.
- Fixed sparse scenes stalling export when world submissions fell below an arbitrary draw-count threshold.
- Fixed the HBUI idle screen appearing in captures while Playback owned input.
- Fixed camera preview stepping backward when native render alpha and replay ticks advanced on different clocks, especially at reduced playback speeds.
- Fixed ordinary observer server synchronization abandoning a parked preview camera after pausing.
- Fixed replay-browser wheel scrolling and crowded timeline labels or click routing obscuring the intended target.

## [0.2.0-mc26.20] - 2026-08-20

### Added

- Added an in-game cinematic camera workflow with camera creation, capture-at-playhead, keyframe editing, sequence binding, live preview, property inspection, and undo/redo.
- Added Smooth, Linear, Ease In, Ease Out, Ease In/Out, Hold, Hermite, and Cubic Bezier camera interpolation.
- Added experimental frame-by-frame H.264 MP4 and PNG-sequence export with configurable tick range, frame rate, resolution, SSAA, warm-up, progress, cancellation, finalization, output validation, and clear-frame retry handling.
- Added D3D11 and D3D12 framebuffer capture paths. D3D12 supports SSAA 1x/2x; D3D11 uses the stable 1x path.
- Added camera-driven observer/chunk tracking and stable-frame warm-up after fast movement or dimension changes.

### Changed

- Flattened the source tree into recording, replay, editor, state, keyframe, exporting, visuals, runtime, packet, and I/O domains.
- Made every recorded dimension change an interpolation boundary. Camera curves never connect across a dimension transition, including when an intermediate dimension has no keyframes.
- Made paused replay use the freely movable observer camera, while active keyframe preview/export uses the sampled timeline camera.
- Reworked replay rendering so preview and export share the camera timeline, entity-pose sampling, observer synchronization, and cross-dimension state machine.
- Unified entity rendering around one sampled pose per frame and temporarily suppressed native movement interpolation during export rendering.
- Reworked chunk recording to preserve native request-mode packets for local worlds while converting inline or cache-enabled server chunks into portable replay data after client decoding.
- Changed export preparation to rely on replay tick, dimension transition, UI stability, and warm-up state instead of requiring every chunk in a fixed camera neighborhood.
- Derived the packaged mod version from the nearest Git release tag so hotfix builds retain the `0.2.0-mc26.20` identifier.
- Set the product version to `0.2.0` and the MC 26.20 release identifier to `v0.2.0-mc26.20`.
- Kept the configuration version in `Config.h` and the recording-file snapshot context version at `1`; no configuration or replay migration layer is provided.
- Replays recorded before this hotfix on affected servers may already be missing portable chunk or custom-entity registry data. Those archives cannot be repaired and must be recorded again; complete `v0.2.0-mc26.20` archives do not require conversion.

### Removed

- Removed compatibility branches for older action payload layouts. Replay archives created by previous Playback releases are incompatible and must be recorded again.

### Fixed

- Fixed preview and export stalls when entering, revisiting, or leaving dimensions.
- Fixed forced-snapshot reader boundaries being considered export-ready before the next replay chunk was applied.
- Fixed camera paths loading or capturing the wrong chunk region during fast movement and cross-dimension export.
- Fixed high-speed player ghosting caused by native and replay render paths observing different interpolated positions.
- Fixed free-camera translation stutter, pause rebound, third-person offsets, mouse grab/release loops, and unnecessary pause-time server teleports.
- Fixed raw camera FOV units, D3D11 supersampling fallback, D3D12 clear-frame recovery, and SSAA values above the stable 2x limit.
- Fixed replay terrain appearing as air on servers that send inline or cache-enabled chunk data.
- Fixed local-world seek failures caused by duplicate chunk columns or missing subchunk sections after server compatibility conversion.
- Fixed resource-pack handshakes discarding actor-registry configuration required to reconstruct custom server entities in newly recorded replays.
- Fixed snapshot application choosing an older LevelChunk record when multiple versions of the same chunk column were present.
- Fixed offline video export stopping when Minecraft lost focus or attempted to open pause or suspend UI.
- Fixed valid exports remaining at frame 0 because a fixed 5x5 camera-neighborhood readiness check could never be satisfied.

## [0.1.2-mc26.20] - 2026-08-03

### Added

- Added replay-browser search, playable/unavailable filters, five sorting modes, grid/details views, import, rename, multi-selection deletion, path copying, and File Explorer integration.
- Added replay thumbnail capture into `icon.png` and thumbnail display in the browser on both D3D11 and D3D12.
- Added in-memory editor groundwork for sequence and world-actor segment operations, camera-track data and keyframes, and undo/redo. Project persistence and video export remain unavailable.
- Added D3D11 rendering support for the native replay UI alongside the existing D3D12 path.

### Changed

- Changed the replay metadata and snapshot stream to require per-chunk dimension/view context, explicit local-player creation, and forced snapshot boundaries. Replays created by `v0.1.1` or earlier are not compatible and must be recorded again after upgrading.
- Kept the internal `Config` version field at its initial value (`1`) and left third-party dependency version declarations unchanged. No configuration or replay migration path is provided.
- Replaced the resource-pack-based replay browser with a native ImGui browser while retaining a lightweight resource-pack button on the main menu.
- Rebuilt the existing replay editor around resizable viewport, details, and timeline panels, zoomable tracks, viewport maximize/restore, and revised transport controls.
- Refactored replay snapshots to carry dimension context and local-player state explicitly, and to force snapshot playback at dimension boundaries.
- Unified command, replay-browser, and editor messages through the English and Simplified Chinese catalogs using LeviLamina's native translation path.
- Bundled the Lucide icon font directly with the mod and reduced the UI resource pack to its main-menu button, bilingual label, and required metadata.
- Consolidated the feature overview in the root README files and replaced the legacy documentation tree with focused installation and source-build guides.

### Fixed

- Restored installed and standalone `playback-ui.mcpack` packaging so the main-menu button is available in complete mod installations and as a separate Release asset.
- Reworked cross-dimension recording and replay handling to close the source chunk at the tick boundary, wait for the target dimension, and apply a dimension-scoped forced snapshot.
- Prevented ordinary forward seeks from reloading snapshots and moving the viewer; snapshot reloads remain for backward seeks, dimension changes, and forced boundaries.
- Improved replay snapshot cleanup and chunk application by refreshing the replay player, isolating chunks by dimension, filtering unsuccessful subchunk responses, and clearing recorded objectives between snapshots.
- Expanded D3D12 command-queue and swap-chain capture to cover additional renderer creation paths.

## [0.1.1-mc26.20] - 2026-07-29

### Added

- Added PDB symbols to release assets to help diagnose crashes.
- Adapted to Minecraft 26.20.4

## [0.1.0-alpha.2] - 2026-07-29

### Changed

- Bundled the Playback UI resource pack with the mod so LeviLauncher and Lip installations load it automatically through LeviLamina.
- Kept `playback-ui.mcpack` available as a standalone release asset for manual import.

  > **This release changes installation packaging only. The replay format and replay runtime behavior are unchanged from `0.1.0-alpha.1`.**

## [0.1.0-alpha.1] - 2026-07-27

### Added

- Client-side recording with asynchronous replay storage and export.
- Main-menu replay browser and isolated replay-world loading.
- Replay timeline controls for pause, seek, speed, and exit.
- Chunk snapshots, cached chunk replay, entity movement, and selected game-packet replay.
- English and Simplified Chinese localization for commands, the replay editor, and the resource-pack UI.

  > **This is the first public test release. Replay files and behavior may change before `1.0.0`.**
  > **Playback currently targets Windows x64 and the LeviLamina `26.10.*` client runtime.**

[Unreleased]: https://github.com/wo55555/Playback/compare/v0.5.1...HEAD
[0.5.1]: https://github.com/wo55555/Playback/compare/v0.5.0...v0.5.1
[0.5.0]: https://github.com/wo55555/Playback/compare/v0.4.4-mc26.20...v0.5.0
[0.4.4-mc26.20]: https://github.com/wo55555/Playback/compare/v0.4.3-mc26.20...v0.4.4-mc26.20
[0.4.3-mc26.20]: https://github.com/wo55555/Playback/compare/v0.4.2-mc26.20...v0.4.3-mc26.20
[0.4.2-mc26.20]: https://github.com/wo55555/Playback/compare/v0.4.1-mc26.20...v0.4.2-mc26.20
[0.4.1-mc26.20]: https://github.com/wo55555/Playback/compare/v0.4.0-mc26.20...v0.4.1-mc26.20
[0.4.0-mc26.20]: https://github.com/wo55555/Playback/compare/v0.3.3-mc26.20...v0.4.0-mc26.20
[0.3.3-mc26.20]: https://github.com/wo55555/Playback/compare/v0.3.2-mc26.20...v0.3.3-mc26.20
[0.3.2-mc26.20]: https://github.com/wo55555/Playback/compare/v0.3.1-mc26.20...v0.3.2-mc26.20
[0.3.1-mc26.40]: https://github.com/wo55555/Playback/releases/tag/v0.3.1-mc26.40
[0.3.1-mc26.20]: https://github.com/wo55555/Playback/compare/v0.3.0-mc26.20...v0.3.1-mc26.20
[0.3.0-mc26.20]: https://github.com/wo55555/Playback/compare/v0.2.1-mc26.20...v0.3.0-mc26.20
[0.2.1-mc26.20]: https://github.com/wo55555/Playback/compare/v0.2.0-mc26.20...v0.2.1-mc26.20
[0.2.0-mc26.20]: https://github.com/wo55555/Playback/compare/v0.1.2-mc26.20...v0.2.0-mc26.20
[0.1.2-mc26.20]: https://github.com/wo55555/Playback/compare/v0.1.1-mc26.20...v0.1.2-mc26.20
[0.1.1-mc26.20]: https://github.com/wo55555/Playback/compare/v0.1.0-alpha.2...v0.1.1-mc26.20
[0.1.0-alpha.2]: https://github.com/wo55555/Playback/compare/v0.1.0-alpha.1...v0.1.0-alpha.2
[0.1.0-alpha.1]: https://github.com/wo55555/Playback/releases/tag/v0.1.0-alpha.1
