#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace playback::integration {

enum class CompatTrackCameraMode : uint8_t {
    Interpolated = 0,
    FirstPerson  = 1,
    ThirdPerson  = 2,
};

struct CompatTrackCameraShot {
    CompatTrackCameraMode      mode{CompatTrackCameraMode::Interpolated};
    std::optional<std::string> subject;
};

struct CompatCameraResolveInput {
    bool                                 exporting{false};
    std::optional<CompatTrackCameraShot> exportRenderShot;
    CompatTrackCameraShot                exportTimelineShot;
    bool                                 interactiveFollow{false};
    bool                                 interactiveThirdPerson{false};
    std::string                          interactiveSubject;
    bool                                 previewPersonShot{false};
    bool                                 previewPersonThirdPerson{false};
    std::string                          previewPersonSubject;
    bool                                 previewCustomThirdPerson{false};
    std::string                          previewCustomThirdPersonSubject;
};

struct CompatCameraResolveResult {
    bool                       firstPersonFollow{false};
    bool                       thirdPersonFollow{false};
    std::optional<std::string> followedSubject;
};

[[nodiscard]] inline CompatCameraResolveResult resolveCompatCamera(CompatCameraResolveInput const& input) {
    auto const fromTrackShot = [](CompatTrackCameraShot const& shot) -> CompatCameraResolveResult {
        if (shot.mode == CompatTrackCameraMode::FirstPerson) {
            return {true, false, shot.subject.value_or(std::string{})};
        }
        if (shot.mode == CompatTrackCameraMode::ThirdPerson) {
            return {false, true, shot.subject.value_or(std::string{})};
        }
        return {};
    };

    if (input.exportRenderShot.has_value()) {
        return fromTrackShot(*input.exportRenderShot);
    }
    if (input.exporting) {
        return fromTrackShot(input.exportTimelineShot);
    }
    if (input.interactiveFollow) {
        return {!input.interactiveThirdPerson, input.interactiveThirdPerson, input.interactiveSubject};
    }
    if (input.previewPersonShot) {
        return {!input.previewPersonThirdPerson, input.previewPersonThirdPerson, input.previewPersonSubject};
    }
    if (input.previewCustomThirdPerson) {
        return {false, true, input.previewCustomThirdPersonSubject};
    }
    return {};
}

struct CompatSessionSnapshot {
    bool     replayActive{false};
    bool     previewing{false};
    bool     paused{false};
    bool     catchingUp{false};
    bool     firstPersonFollow{false};
    bool     thirdPersonFollow{false};
    bool     firstPersonModHudVisible{false};
    bool     wholeHudHidden{false};
    int32_t  currentTick{0};
    int32_t  totalTicks{0};
    double   playbackSpeed{0.0};
    double   replayTimeSeconds{0.0};
    uint64_t recordedPlayerRuntimeId{0};
    uint64_t followedActorRuntimeId{0};
};

// Updates the live replay clock exposed through PlaybackState; jumped marks a seek or restart.
void setCompatReplayClock(int64_t tick, bool jumped) noexcept;
// Frame fraction in [0, 1] for the active replay clock; empty clears the override.
void setCompatReplayPartial(std::optional<float> partial) noexcept;
void clearCompatReplayClock() noexcept;

void publishCompatSessionSnapshot(CompatSessionSnapshot const& snapshot) noexcept;
void clearCompatSessionSnapshot() noexcept;

} // namespace playback::integration
