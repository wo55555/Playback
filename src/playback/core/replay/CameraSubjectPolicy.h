#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayTypes.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

enum class CameraSubjectKind : std::uint8_t { None, Recorder, RemotePlayer, NonPlayer };

[[nodiscard]] inline bool isCameraSubjectEyeHeightValid(float eye) noexcept {
    return std::isfinite(eye) && eye > 0.05f && eye < 64.f;
}

[[nodiscard]] inline float resolveCameraSubjectEyeHeight(float eye, float height) noexcept {
    if (isCameraSubjectEyeHeightValid(eye)) return eye;
    return std::isfinite(height) && height > 0.f ? height * 0.85f : 0.f;
}

[[nodiscard]] inline std::optional<std::int64_t>
resolveCameraSubjectKey(std::string_view key, std::optional<std::int64_t> recorderId) noexcept {
    return key.empty() ? recorderId : parseEntityChoice(key);
}

[[nodiscard]] constexpr CameraSubjectKind
classifyCameraSubject(std::optional<std::int64_t> id, bool knownPlayer) noexcept {
    if (!id || *id == 0 || *id == -1) return CameraSubjectKind::None;
    if (*id == protocol::kRecordedPlayerUniqueId) return CameraSubjectKind::Recorder;
    return knownPlayer ? CameraSubjectKind::RemotePlayer : CameraSubjectKind::NonPlayer;
}

[[nodiscard]] constexpr bool isPlayerSubject(CameraSubjectKind kind) noexcept {
    return kind == CameraSubjectKind::Recorder || kind == CameraSubjectKind::RemotePlayer;
}

// Rotation in place leaves the camera inside the subject. Use the native park position tolerance.
template <class Live, class Pose>
[[nodiscard]] bool stillAtParkedEye(Live const& live, Pose const& eye) noexcept {
    return !live.valid || !live.hasPosition
        || (std::fabs(live.x - eye.x) <= 0.05f && std::fabs(live.y - eye.y) <= 0.05f
            && std::fabs(live.z - eye.z) <= 0.05f);
}

enum class ReplayCameraReadSource : std::uint8_t { Renderer, Client, Unavailable };

[[nodiscard]] constexpr ReplayCameraReadSource resolveReplayCameraReadSource(bool renderer, bool client) noexcept {
    if (renderer) return ReplayCameraReadSource::Renderer;
    return client ? ReplayCameraReadSource::Client : ReplayCameraReadSource::Unavailable;
}

[[nodiscard]] constexpr float resolveReplayCameraFov(std::optional<float> rendered, float fallback) noexcept {
    return rendered.value_or(fallback);
}

[[nodiscard]] constexpr bool shouldCaptureReplaySleepingView(bool sleeping, bool foreign) noexcept {
    return sleeping && !foreign;
}

[[nodiscard]] constexpr int
resolveTargetViewPerspective(bool controlledCamera, bool thirdPerson, int baselinePerspective) noexcept {
    if (thirdPerson) return 1;
    return controlledCamera ? 0 : baselinePerspective;
}

[[nodiscard]] constexpr int resolveReplayViewPerspective(
    bool controlledCamera,
    bool following,
    bool followThirdPerson,
    bool allowFreeCamThirdPerson,
    int  baselinePerspective
) noexcept {
    if (!controlledCamera) return baselinePerspective;
    if (following) return followThirdPerson ? ((baselinePerspective == 2) ? 2 : 1) : 0;
    return allowFreeCamThirdPerson ? baselinePerspective : 0;
}

// Target and replay resolution take a single baseline. Here free camera can retain a live perspective change
// while follow mode uses the saved perspective to preserve the original third-person direction.
[[nodiscard]] constexpr int resolveEffectiveViewPerspective(
    bool controlledCamera,
    bool following,
    bool followThirdPerson,
    bool allowFreeCamThirdPerson,
    int  currentPerspective,
    int  savedPerspective
) noexcept {
    int const baseline = !following && allowFreeCamThirdPerson ? currentPerspective : savedPerspective;
    return resolveReplayViewPerspective(
        controlledCamera, following, followThirdPerson, allowFreeCamThirdPerson, baseline
    );
}

enum class SubjectCameraMode : std::uint8_t {
    NoneOrInterpolated = 0,
    FirstPerson        = 1,
    ThirdPerson        = 2,
};

struct CameraSubjectPolicy {
    bool hideSubject = false;
    bool thirdPerson = false;
};

[[nodiscard]] constexpr CameraSubjectPolicy evaluateCameraSubjectPolicy(SubjectCameraMode mode) noexcept {
    return {mode == SubjectCameraMode::FirstPerson, mode == SubjectCameraMode::ThirdPerson};
}

template <typename TMode>
[[nodiscard]] constexpr CameraSubjectPolicy evaluateCameraModeSubjectPolicy(TMode mode) noexcept {
    if (mode == TMode::FirstPerson) return evaluateCameraSubjectPolicy(SubjectCameraMode::FirstPerson);
    if (mode == TMode::ThirdPerson) return evaluateCameraSubjectPolicy(SubjectCameraMode::ThirdPerson);
    return {};
}

template <typename TMode>
[[nodiscard]] constexpr CameraSubjectPolicy
evaluateOptionalCameraModeSubjectPolicy(std::optional<TMode> const& mode) noexcept {
    return mode ? evaluateCameraModeSubjectPolicy(*mode) : CameraSubjectPolicy{};
}

[[nodiscard]] constexpr CameraSubjectPolicy
evaluateFollowSubjectPolicy(bool followingSubject, bool thirdPerson) noexcept {
    if (!followingSubject) return {};
    return evaluateCameraSubjectPolicy(thirdPerson ? SubjectCameraMode::ThirdPerson : SubjectCameraMode::FirstPerson);
}

} // namespace playback::core::replay
