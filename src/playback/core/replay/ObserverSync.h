#pragma once

#include "playback/core/model/Vec3.h"
#include "playback/core/replay/EntityPoseInterpolation.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace playback::core::replay {

inline constexpr uint32_t kReplayObserverPulseTicks = 2;

class ServerSubTickAllowance {
public:
    void allowAtLeast(uint32_t ticks) noexcept;
    void allowObserverTeleport() noexcept { allowAtLeast(kReplayObserverPulseTicks); }
    bool tryConsume() noexcept;
    void reset() noexcept;
    uint32_t load() const noexcept;

private:
    std::atomic<uint32_t> mTicks{};
};

struct ServerObserverColumn {
    int32_t chunkX{}, chunkZ{};
    bool operator==(ServerObserverColumn const&) const = default;

    [[nodiscard]] bool needsSync(
        std::optional<ServerObserverColumn> succeeded, bool sameGuard, bool explicitForce, bool retry
    ) const noexcept;
};

struct ObserverPose {
    model::Vec3 position{}; // Eye position, including for third-person follow.
    float       yaw{};
    float       pitch{};
    float       roll{};
    float       fov{70.0f};
    bool        valid{};
};

struct ObserverSyncConfig {
    float movementThreshold{0.01f};
    float teleportDistance{16.0f};
    float snapbackTolerance{0.01f};
};

struct ObserverSyncPlan {
    uint64_t    generation{};
    uint64_t    sessionId{};
    int32_t     dimensionId{-1};
    model::Vec3 feet{};
    int32_t     chunkX{};
    int32_t     chunkZ{};
    float       yaw{};
    float       pitch{};
    bool        forced{};
    bool        correctionResetRequired{true};

    // Capture the plan by value in queued work. Discarding the last copy permits retry.
    struct Pending {};
    std::shared_ptr<Pending> pending;
};

class ObserverSync {
public:
    explicit ObserverSync(ObserverSyncConfig config = {}) noexcept;
    [[nodiscard]] std::optional<ObserverSyncPlan>
    planSync(ObserverPose const& pose, uint64_t sessionId, int32_t dimensionId, bool force = false);
    [[nodiscard]] bool isCurrent(uint64_t generation) const noexcept;
    [[nodiscard]] bool hasPending() const noexcept;
    // Only the newest request can complete. A failed apply or snapback forces the next plan.
    bool complete(uint64_t generation, bool success) noexcept;
    bool markCorrectionApplied(uint64_t generation) noexcept { return complete(generation, true); }
    [[nodiscard]] bool verifyNoSnapback(model::Vec3 nextTickFeet, std::optional<float> tolerance = {}) noexcept;
    void invalidate() noexcept;

private:
    ObserverSyncConfig                       mConfig;
    mutable std::mutex                       mMutex;
    uint64_t                                 mGeneration{};
    std::optional<ObserverSyncPlan>          mLatest;
    std::weak_ptr<ObserverSyncPlan::Pending> mPending;
    bool                                     mRetry{};
};

class RecordingCameraSampler {
public:
    [[nodiscard]] std::optional<CameraOffsetSample> sample(
        std::optional<model::Vec3> rawEye,
        std::optional<float>       rawFov,
        ObserverPose const&        livePose,
        ObserverPose const*        pinnedPose = nullptr
    ) noexcept;
    void resetCache() noexcept { mLast.reset(); }

private:
    std::optional<CameraOffsetSample> mLast;
};

} // namespace playback::core::replay
