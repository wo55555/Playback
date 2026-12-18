#pragma once

#include "playback/game/View.h"

#include <cstdint>
#include <optional>

namespace playback::platform::android::mc {

struct ObserverSyncPlan {
    uint64_t          generation{};
    uint64_t          sessionId{};
    int32_t           dimensionId{-1};
    core::model::Vec3 feet{};
    int32_t           chunkX{};
    int32_t           chunkZ{};
    bool              correctionResetRequired{true};
};

class ObserverSyncTracker {
public:
    [[nodiscard]] std::optional<ObserverSyncPlan>
                       planSync(game::CameraPose const& pose, uint64_t sessionId, int32_t dimensionId) noexcept;
    [[nodiscard]] bool markCorrectionApplied(uint64_t generation) noexcept;
    [[nodiscard]] bool isCurrent(uint64_t generation) const noexcept {
        return mLatest && mLatest->generation == generation;
    }
    [[nodiscard]] bool verifyNoSnapback(core::model::Vec3 nextTickFeet, float tolerance) const noexcept;
    void               invalidate() noexcept;

private:
    uint64_t                        mGeneration{};
    std::optional<ObserverSyncPlan> mLatest;
};

class RecordingCameraSampler {
public:
    [[nodiscard]] std::optional<game::RecordingCameraSample> sample(
        std::optional<core::model::Vec3> rawEye,
        std::optional<float>             rawFov,
        game::CameraPose const&          livePose,
        game::CameraPose const*          pinnedPose = nullptr
    ) noexcept;
    void resetCache() noexcept { mLast.reset(); }

private:
    std::optional<game::RecordingCameraSample> mLast;
};

} // namespace playback::platform::android::mc
