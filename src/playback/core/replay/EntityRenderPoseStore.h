#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/replay/EntityPoseInterpolation.h"
#include "playback/core/replay/ReplaySampleTime.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace playback::core::replay {

class EntityRenderPoseStore {
public:
    static EntityRenderKey keyForActor(std::int64_t uid) noexcept {
        auto const bits = static_cast<std::uint64_t>(uid);
        return {static_cast<std::uint32_t>(bits >> 32), static_cast<std::uint32_t>(bits)};
    }

    static bool isFinitePose(EntityRenderPose const& p) noexcept {
        return std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z)
            && std::isfinite(p.pitch) && std::isfinite(p.yaw) && std::isfinite(p.headYaw) && std::isfinite(p.bodyYaw);
    }

    void recordSample(format::EntityMoveSample const& s) {
        EntityRenderPose const cur{{s.x, s.y, s.z}, s.pitch, s.yaw, s.headYaw, s.bodyYaw};
        if (!isFinitePose(cur)) return;

        std::lock_guard lock(mMutex);
        auto const id = s.actorUniqueId;
        auto const it = mLatest.find(id);
        mHistory.queuePose(keyForActor(id), it == mLatest.end() ? cur : it->second, cur);
        mLatest[id] = cur;
        mHasPending = true;
    }

    void queueWalkAnimation(
        std::int64_t uid, float previousSpeed, float currentSpeed, float previousPos, float currentPos
    ) {
        std::lock_guard lock(mMutex);
        mHistory.queueWalkAnimation(keyForActor(uid), previousSpeed, currentSpeed, previousPos, currentPos);
        mHasPending = true;
    }

    void removeWalkAnimation(std::int64_t uid) {
        std::lock_guard lock(mMutex);
        mHistory.removeWalkAnimation(keyForActor(uid));
    }

    void queueCameraOffset(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view = std::nullopt) {
        std::lock_guard lock(mMutex);
        mHistory.queueCameraOffset(offset, fov, view);
        mHasPending = true;
    }

    void commitTick(std::int64_t tick) {
        std::lock_guard lock(mMutex);
        if (tick < 0 || (tick == mLastCommittedTick && !mHasPending)) return;
        mHistory.commit(tick);
        mLastCommittedTick = tick;
        mHasPending        = false;
    }

    void removeActor(std::int64_t uid) {
        std::lock_guard lock(mMutex);
        mLatest.erase(uid);
        mHistory.remove(keyForActor(uid));
    }

    void clear() noexcept {
        std::lock_guard lock(mMutex);
        mHistory.clear();
        mLatest.clear();
        mLastCommittedTick = -1;
        mHasPending        = false;
    }

    [[nodiscard]] std::optional<EntityRenderPose> samplePose(std::int64_t uid, ReplaySampleTime const& time) const {
        std::lock_guard lock(mMutex);
        auto const pose = mHistory.sampleCommittedPose(keyForActor(uid), time);
        if (!pose || !isFinitePose(*pose)) return std::nullopt;
        return pose;
    }

    [[nodiscard]] std::optional<EntityWalkAnimationSample>
    sampleWalkAnimation(std::int64_t uid, ReplaySampleTime const& time) const {
        std::lock_guard lock(mMutex);
        auto const walk = mHistory.sampleWalkAnimation(keyForActor(uid), time);
        if (!walk || !std::isfinite(walk->speed) || !std::isfinite(walk->pos)) return std::nullopt;
        return walk;
    }

    [[nodiscard]] std::optional<CameraOffsetSample> sampleCameraOffset(ReplaySampleTime const& time) const {
        std::lock_guard lock(mMutex);
        return mHistory.sampleCameraOffset(time);
    }

    [[nodiscard]] bool hasCommittedPoses() const noexcept {
        std::lock_guard lock(mMutex);
        return mHistory.hasCommittedPoses();
    }

    [[nodiscard]] std::int64_t lastCommittedTick() const noexcept {
        std::lock_guard lock(mMutex);
        return mLastCommittedTick;
    }

private:
    mutable std::mutex                                 mMutex;
    EntityPoseHistory                                  mHistory;
    std::unordered_map<std::int64_t, EntityRenderPose> mLatest;
    std::int64_t                                       mLastCommittedTick{-1};
    bool                                               mHasPending{false};
};

struct EntityPoseSampler {
    std::shared_ptr<EntityRenderPoseStore const> store;

    explicit operator bool() const noexcept { return static_cast<bool>(store); }

    [[nodiscard]] std::optional<EntityRenderPose> sample(std::int64_t actorUniqueId, ReplaySampleTime const& time) const {
        return store ? store->samplePose(actorUniqueId, time) : std::nullopt;
    }

    [[nodiscard]] std::optional<EntityWalkAnimationSample>
    sampleWalkAnimation(std::int64_t actorUniqueId, ReplaySampleTime const& time) const {
        return store ? store->sampleWalkAnimation(actorUniqueId, time) : std::nullopt;
    }

    [[nodiscard]] bool hasCommittedPoses() const noexcept { return store && store->hasCommittedPoses(); }
};

} // namespace playback::core::replay
