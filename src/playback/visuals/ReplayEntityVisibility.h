#pragma once

#include "playback/core/replay/EntityVisibilityDiff.h"

class Actor;

namespace playback::visuals {

// Resolved form of a scene's visibility settings, pushed by the editor controller whenever the active scene's
// settings or the replay's entity list change.
using EntityVisibilitySnapshot = core::replay::EntityVisibilityState;

// Installs the render, effects, name tag and particle hooks. Installed with the mod; every hook is a no-op outside
// a replay.
[[nodiscard]] bool tryHookReplayEntityVisibility(bool enable);
void               hookReplayEntityVisibility(bool enable);
[[nodiscard]] bool isReplayParticleHideHooked() noexcept;

// Thread-safe; render threads read the latest snapshot without locking.
void setEntityVisibility(EntityVisibilitySnapshot snapshot);
void clearEntityVisibility();

// True when the actor should not be drawn in replay preview or export.
[[nodiscard]] bool isReplayEntityFilteredOut(Actor const& actor) noexcept;

// The render filter category that decides whether an actor is drawn; spectators count as players.
using EntityFilterCategory = core::replay::EntityFilterCategory;

[[nodiscard]] EntityFilterCategory replayEntityFilterCategory(Actor const& actor);

// True when particles should not be drawn in replay preview or export.
[[nodiscard]] bool areReplayParticlesHidden() noexcept;

} // namespace playback::visuals
