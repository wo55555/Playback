#pragma once

#include <optional>

class HudScreenController;

namespace playback::visuals {

// The replay observer is a spectator, so the HUD hides the hotbar, hunger, armor and experience. While the view is
// driven by the recorded player, these hooks make the HUD take the recorded player's game mode instead. The inventory
// and attributes it then draws are mirrored onto the observer by the replay session.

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

// Installs the hooks on first use.
void installReplayHudHooks();

// Removes the hooks; called when the mod unloads.
void releaseReplayHudHooks();

// Syncs the HUD screen controller's creative/spectator flags to the driven replay subject; returns true if changed.
[[nodiscard]] bool syncReplayHudGameType(HudScreenController& controller);

// The recorded player's game mode (GameType value), or -1 while unknown. Safe to call from any thread.
void setReplayHudGameType(int gameType);

// True while first-person mod HUD overlays should render during replay or export.
[[nodiscard]] bool shouldShowFirstPersonModHud();

} // namespace playback::visuals
