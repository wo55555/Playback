#pragma once

#include <cstdint>
#include <optional>

namespace playback::core::replay {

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
