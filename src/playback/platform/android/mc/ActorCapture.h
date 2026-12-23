#pragma once

#include "playback/game/caps/WorldTypes.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

namespace playback::platform::android::mc {

struct ActorKeyHash {
    std::size_t operator()(game::ActorKey key) const noexcept {
        return static_cast<std::uint64_t>(key.uniqueId) ^ std::rotl(key.runtimeId, 32);
    }
};

// Game-thread only. The raw actor is borrowed for the duration of the callback.
[[nodiscard]] bool visitActorPoses(
    AndroidGameRuntime const&,
    void* level,
    std::int32_t dimension,
    std::function<bool(void*, game::ActorState&&)> const& visit
);
[[nodiscard]] std::optional<game::ActorState>
readActorPose(void* actor, AndroidGameAnchors const&, std::int32_t dimension, game::ActorKey expected);
[[nodiscard]] bool readActorMetadata(void* actor, game::ActorState&);

} // namespace playback::platform::android::mc
