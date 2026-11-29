#pragma once

#include <algorithm>
#include <cmath>

namespace playback::audio {

[[nodiscard]] inline float computeMemorySoundVolume(
    float baseVolume,
    bool  isFirstPersonRecorderFollow,
    bool  is3D,
    float minDistance,
    float maxDistance,
    float cameraDistanceToRecorder
) noexcept {
    if (baseVolume <= 0.0f || !std::isfinite(baseVolume)) return 0.0f;
    if (isFirstPersonRecorderFollow || is3D || !std::isfinite(cameraDistanceToRecorder)
        || cameraDistanceToRecorder < 0.0f) {
        return baseVolume;
    }

    float const nearDist = (std::max)(std::isfinite(minDistance) ? minDistance : 0.0f, 2.0f);
    float       farDist  = (std::max)((std::isfinite(maxDistance) ? maxDistance : 0.0f) * 2.0f, 32.0f);
    if (farDist <= nearDist) farDist = nearDist + 1.0f;

    if (cameraDistanceToRecorder <= nearDist) return baseVolume;
    if (cameraDistanceToRecorder >= farDist) return 0.0f;

    float const t    = (cameraDistanceToRecorder - nearDist) / (farDist - nearDist);
    float const gain = (1.0f - t) * (1.0f - t);
    return baseVolume * gain;
}

} // namespace playback::audio
