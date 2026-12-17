#pragma once

// The preview gain follows the export capture's tap, so it never changes an exported file.
namespace playback::audio::preview {

void                setMuted(bool muted);
[[nodiscard]] bool  isMuted();
void                setClipMuted(bool muted);
[[nodiscard]] bool  isClipMuted();
void                setVolume(float volume);
[[nodiscard]] float volume();
void                setSilentWhilePaused(bool silent);
[[nodiscard]] bool  isSilentWhilePaused();

// Main thread, once per client update.
void update(bool replayActive, bool replayPaused, bool replaySeeking, bool exporting);

// Any thread: a world sound the game starts right now should be stopped at once.
[[nodiscard]] bool shouldDropNewSounds();
void               setShouldDropNewSounds(bool drop);

// A failed detach preserves playback state; retry before unbinding the stage.
[[nodiscard]] bool reset();
// Clears transient clip-mute and drop-new-sounds flags while preserving user mute/volume/silent-while-paused
// preferences.
void resetPlaybackState();
// Resets all preview audio state (including user preferences) to defaults.
void resetState();

} // namespace playback::audio::preview
