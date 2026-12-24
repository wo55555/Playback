#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/model/Vec3.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::recording {

struct LivePoseSample {
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
    bool  valid{false};
    bool  hasPosition{false};
    bool  hasRotation{false};
    bool  hasFov{false};
    bool  hasGrounded{false};
    bool  onGround{true};

    [[nodiscard]] bool hasExplicitComponentFlags() const noexcept {
        return hasPosition || hasRotation || hasFov || hasGrounded;
    }
    [[nodiscard]] bool positionValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasPosition : valid) && std::isfinite(x) && std::isfinite(y)
            && std::isfinite(z);
    }
    [[nodiscard]] bool rotationValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasRotation : valid) && std::isfinite(yaw) && std::isfinite(pitch);
    }
    [[nodiscard]] bool fovValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasFov : valid) && std::isfinite(fov) && fov > 1.0f && fov < 179.0f;
    }
    [[nodiscard]] bool groundedValid() const noexcept { return hasGrounded; }
    [[nodiscard]] bool isComplete() const noexcept { return positionValid() && rotationValid(); }
};

struct CameraPose {
    core::model::Vec3 position{};
    float             yaw{0.0f};
    float             pitch{0.0f};
    float             roll{0.0f};
    float             fov{70.0f};
    bool              valid{false};
};

struct ColumnState {
    bool                    loaded{}, empty{};
    std::optional<uint64_t> fingerprint;
    [[nodiscard]] bool      ready() const noexcept { return loaded && !empty; }
};
struct SerializedColumn {
    format::SerializedPacket              level;
    std::vector<format::SerializedPacket> subs;
    std::string                           persistentChunk;
    [[nodiscard]] bool                    validFor(int32_t dimension, int32_t x, int32_t z) const;
};

struct LiveActorSnapshot {
    std::int64_t         uniqueId{0};
    std::uint64_t        runtimeId{0};
    std::int32_t         dimensionId{0};
    std::string          typeId;
    std::string          displayName;
    core::model::Vec3    position{};
    float                yaw{0.0f};
    float                pitch{0.0f};
    float                headYaw{0.0f};
    bool                 isPlayer{};
    bool                 onGround{};
    std::optional<float> bodyYaw;
    bool                 alive{true};
    // Uses native identity on read; core remaps it before passing it to the tracker.
    std::optional<format::SerializedPacket> spawnPacket;
    bool                                   swinging{false};
    int                                    swingTime{0};
};

} // namespace playback::core::recording
