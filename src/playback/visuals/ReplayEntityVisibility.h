#pragma once

#include <cstdint>
#include <unordered_set>

class Actor;

namespace playback::visuals {

// Resolved form of a scene's visibility settings, pushed by the editor controller whenever the active scene's
// settings or the replay's entity list change.
struct EntityVisibilitySnapshot {
    std::unordered_set<int64_t> hiddenUniqueIds; // ActorUniqueID::rawID

    bool hidePlayers{false};
    bool hideSpectators{false};
    bool hideHostileMobs{false};
    bool hidePassiveMobs{false};
    bool hideItemDrops{false};
    bool hideXpOrbs{false};
    bool hideProjectiles{false};
    bool hideOtherEntities{false};
    bool hideParticles{false};
};

// Installs the render, effects, name tag and particle hooks. Installed with the mod; every hook is a no-op outside
// a replay.
void hookReplayEntityVisibility(bool enable);

// Thread-safe; render threads read the latest snapshot without locking.
void setEntityVisibility(EntityVisibilitySnapshot snapshot);
void clearEntityVisibility();

// True when the actor should not be drawn in replay preview or export.
[[nodiscard]] bool isReplayEntityFilteredOut(Actor const& actor) noexcept;

// The render filter category that decides whether an actor is drawn; spectators count as players.
enum class EntityFilterCategory : uint8_t {
    Players,
    HostileMobs,
    PassiveMobs,
    ItemDrops,
    XpOrbs,
    Projectiles,
    Other,
};

[[nodiscard]] EntityFilterCategory replayEntityFilterCategory(Actor const& actor);

// True when particles should not be drawn in replay preview or export.
[[nodiscard]] bool areReplayParticlesHidden() noexcept;

} // namespace playback::visuals
