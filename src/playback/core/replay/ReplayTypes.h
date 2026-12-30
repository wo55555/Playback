#pragma once

#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/keyframe/CameraRenderState.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace playback::core::replay {

using ReplayEntityInfo          = WorldEntitySnapshot;
using ReplaySessionCapabilities = ReplayCapabilities;
using LivePose                  = LivePoseSample;

enum class ReplayExportTickState : uint8_t { Unavailable, Waiting, Ready, Invalid, Failed };

struct ReplayPlayerInfo {
    std::string uuid, name;
    bool        recorder{}, present{};
    bool        sneaking{false};
    bool        blocking{false};
    bool        usingItem{false};
    bool        onFire{false};
    bool        sleeping{false};
};

struct CapturedCameraPose {
    double x{}, y{}, z{};
    float  yaw{}, pitch{}, roll{}, fov{70.f};

    [[nodiscard]] keyframe::CameraRenderState toRenderState() const noexcept {
        return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z), yaw, pitch, roll, fov};
    }
};

struct OrbitCameraSnapshot {
    model::Vec3 offset{};
    float       distance{4.f}, yaw{}, pitch{}, fov{70.f};
};

inline constexpr std::string_view EntityChoicePrefix = "entity:";

[[nodiscard]] inline std::string makeEntityChoice(int64_t rawId) {
    return std::string{EntityChoicePrefix} + std::to_string(rawId);
}

[[nodiscard]] inline std::optional<int64_t> parseEntityChoice(std::string_view choice) {
    if (!choice.starts_with(EntityChoicePrefix)) return std::nullopt;
    choice.remove_prefix(EntityChoicePrefix.size());
    int64_t value{};
    auto const [end, error] = std::from_chars(choice.data(), choice.data() + choice.size(), value);
    if (error != std::errc{} || end != choice.data() + choice.size()) return std::nullopt;
    return value;
}

inline constexpr std::array<float, 9> PlaybackSpeeds{0.05f, 0.1f, 0.2f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f};
inline constexpr float                kMinPlaybackSpeed = PlaybackSpeeds.front();
inline constexpr float                kMaxPlaybackSpeed = PlaybackSpeeds.back();

[[nodiscard]] inline std::span<float const> playbackSpeeds() noexcept { return PlaybackSpeeds; }

[[nodiscard]] inline float clampReplaySimTimeScale(float scale) noexcept {
    return std::isfinite(scale) ? std::clamp(scale, kMinPlaybackSpeed, kMaxPlaybackSpeed) : 1.0f;
}

} // namespace playback::core::replay
