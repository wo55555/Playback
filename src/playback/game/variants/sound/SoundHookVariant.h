#pragma once

#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/shared_types/legacy/LevelSoundEvent.h"

#include <optional>
#include <string>
#include <variant>

class ActorSoundIdentifier;

namespace playback::game::variants {

using SoundEventValue = std::variant<std::monostate, SharedTypes::Legacy::LevelSoundEvent, std::string>;

using PredictedSoundCallback = void (*)(
    SoundEventValue const&      soundValue,
    Vec3 const&                 pos,
    int                         data,
    ActorSoundIdentifier const& actor,
    bool                        isGlobal,
    std::optional<Vec3> const&  fireAtPosition
);

void setClientPredictedSoundCallback(PredictedSoundCallback callback) noexcept;

[[nodiscard]] bool hookClientWorldSound(bool enable);

} // namespace playback::game::variants
