#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace playback::editor::ui {

// Yaw and pitch committed together with a roll edit. A draft that is still being typed wins over the
// stored keyframe, so finishing the roll slider does not throw that edit away.
[[nodiscard]] inline std::array<float, 3> rotationCommitValues(
    float storedYaw,
    float storedPitch,
    float roll,
    bool  yawPitchDraftActive,
    float draftYaw,
    float draftPitch
) noexcept {
    float const yaw   = yawPitchDraftActive && std::isfinite(draftYaw) ? draftYaw : storedYaw;
    float const pitch = yawPitchDraftActive && std::isfinite(draftPitch) ? draftPitch : storedPitch;
    return {yaw, pitch, std::clamp(roll, -180.0f, 180.0f)};
}

} // namespace playback::editor::ui
