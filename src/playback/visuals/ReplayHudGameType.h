#pragma once

#include <optional>

namespace playback::visuals {

// The game mode the HUD should copy while a replay subject is on screen, or nothing when the observer's own HUD stays.
// A hidden hotbar leaves the observer's spectator HUD in place, because that HUD has no hotbar of its own.
// recordedGameType is a GameType value, or -1 while the recorded mode is still unknown. Another player's unknown,
// spectator, default or undefined mode still shows the survival HUD.
[[nodiscard]] inline std::optional<int>
drivenReplayHudGameType(bool hotbarHidden, int recordedGameType, bool subjectIsRecorder) {
    constexpr int unknownGameType = -1;
    constexpr int survival        = 0;
    constexpr int spectator       = 6;
    constexpr int gameTypeDefault = 5;
    if (hotbarHidden) return std::nullopt;
    if (!subjectIsRecorder) {
        // Unknown covers both an unset mode and GameType::Undefined, which share the value -1.
        if (recordedGameType == unknownGameType || recordedGameType == spectator
            || recordedGameType == gameTypeDefault) {
            return survival;
        }
        return recordedGameType;
    }
    if (recordedGameType == unknownGameType) return std::nullopt;
    return recordedGameType;
}

} // namespace playback::visuals
