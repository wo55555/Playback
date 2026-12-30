#pragma once

#include "playback/core/replay/EntityPoseInterpolation.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ActorRot {
    float pitch{};
    float yaw{};
};

enum class RotationPrevPolicy : std::uint8_t { SnapToCurrent, KeepPrevious };

struct ActorPoseSnapshot {
    EntityRenderPosition pos{}, posDelta{};
    ActorRot             rot{};
    float                headYaw{}, bodyYaw{};
};

struct ReplayCaptureInterp {
    bool position{}, rotation{}, headYaw{};
};

[[nodiscard]] constexpr ReplayCaptureInterp planReplayCaptureInterp(
    bool hasInterpolator,
    bool hasPassenger,
    int  posSteps,
    int  rotSteps,
    int  headSteps
) noexcept {
    bool const enabled = hasInterpolator && !hasPassenger;
    return {enabled && posSteps > 0, enabled && rotSteps > 0, enabled && headSteps > 0};
}

struct InterpWrite {
    bool                 writePos{};
    bool                 clearPosSteps{};
    EntityRenderPosition pos{};
    ActorRot             rot{};
    float                headYaw{};
    bool                 clearRotAndHeadSteps{};
    bool                 clearActive{};
};

struct ActorPoseWrite {
    bool                 writePos{};
    EntityRenderPosition pos{}, posPrev{}, posDelta{};
    ActorRot             rot{}, rotPrev{};
    float                head{}, headO{}, body{}, bodyO{};
};

struct RenderPoseWritePlan : ActorPoseWrite {
    InterpWrite interp{};
    bool        syncAabb{};
};

[[nodiscard]] inline bool isFinitePosition(EntityRenderPosition const& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

[[nodiscard]] inline bool isFiniteRot(ActorRot const& r) noexcept {
    return std::isfinite(r.pitch) && std::isfinite(r.yaw);
}

[[nodiscard]] inline bool isFinitePoseSnapshot(ActorPoseSnapshot const& snap) noexcept {
    return isFinitePosition(snap.pos) && isFinitePosition(snap.posDelta) && isFiniteRot(snap.rot)
        && std::isfinite(snap.headYaw) && std::isfinite(snap.bodyYaw);
}

[[nodiscard]] inline bool isFiniteActorPoseWrite(ActorPoseWrite const& write) noexcept {
    return (!write.writePos
            || (isFinitePosition(write.pos) && isFinitePosition(write.posPrev)
                && isFinitePosition(write.posDelta)))
        && isFiniteRot(write.rot) && isFiniteRot(write.rotPrev) && std::isfinite(write.head)
        && std::isfinite(write.headO) && std::isfinite(write.body) && std::isfinite(write.bodyO);
}

[[nodiscard]] inline bool isFiniteWalkAnimSample(EntityWalkAnimationSample const& walk) noexcept {
    return std::isfinite(walk.speed) && std::isfinite(walk.pos);
}

[[nodiscard]] inline RenderPoseWritePlan
makeRenderPosePlan(bool writePos, EntityRenderPose const& pose, EntityRenderPosition posDelta) noexcept {
    auto const     pos       = pose.position;
    ActorRot const rot{pose.pitch, pose.yaw};
    bool const     safePos   = writePos && isFinitePosition(pos);
    auto const     safeDelta = isFinitePosition(posDelta) ? posDelta : EntityRenderPosition{};
    return {
        {safePos, pos, pos, safeDelta, rot, rot, pose.headYaw, pose.headYaw, pose.bodyYaw, pose.bodyYaw},
        {safePos, safePos, pos, rot, pose.headYaw, true, true},
        safePos,
    };
}

struct RenderFreezeWritePlan : ActorPoseWrite {
    bool clearInterpStepsOnly{};
};

[[nodiscard]] inline RenderFreezeWritePlan makeRenderFreezePlan(ActorPoseSnapshot const& snap) noexcept {
    bool const safePos   = isFinitePosition(snap.pos);
    auto const safeDelta = isFinitePosition(snap.posDelta) ? snap.posDelta : EntityRenderPosition{};
    return {
        {safePos, snap.pos, snap.pos, safeDelta, snap.rot, snap.rot, snap.headYaw, snap.headYaw, snap.bodyYaw, snap.bodyYaw},
        true,
    };
}

struct TickMoveWritePlan : ActorPoseWrite {
    InterpWrite interp{};
    bool        syncAabb{};
};

[[nodiscard]] constexpr TickMoveWritePlan makeTickMovePlan(
    bool                     writePos,
    EntityRenderPosition     pos,
    EntityRenderPosition     prevPos,
    ActorRot                 rot,
    float                    headYaw,
    float                    bodyYaw,
    ActorPoseSnapshot const& prevSnap,
    RotationPrevPolicy       prevPolicy
) noexcept {
    bool const keep = prevPolicy == RotationPrevPolicy::KeepPrevious;
    auto const delta = writePos ? EntityRenderPosition{pos.x - prevPos.x, pos.y - prevPos.y, pos.z - prevPos.z}
                                : prevSnap.posDelta;
    return {
        {writePos, pos, prevPos, delta, rot, keep ? prevSnap.rot : rot,
         headYaw, keep ? prevSnap.headYaw : headYaw, bodyYaw, keep ? prevSnap.bodyYaw : bodyYaw},
        {writePos, writePos, pos, rot, headYaw, true, writePos},
        writePos,
    };
}

struct ResetWritePlan {
    RenderFreezeWritePlan render{};
    bool                  zeroPosDelta{};
    EntityRenderPosition  interpPos{};
    ActorRot              interpRot{};
    float                 interpHeadYaw{};
};

[[nodiscard]] inline ResetWritePlan makeResetPlan(ActorPoseSnapshot const& snap, float savedInterpHeadYaw) noexcept {
    return {makeRenderFreezePlan(snap), true, snap.pos, snap.rot, savedInterpHeadYaw};
}

struct ResetClearWritePlan {
    bool zeroWalkAnim{};
    bool zeroMovementThisTick{};
    bool syncPosPrev{};
    bool syncRotPrev{};
    bool syncInterpTarget{};
    bool clearInterpSteps{};
    bool clearCorrectedFlag{};
};

[[nodiscard]] constexpr ResetClearWritePlan makeResetClearPlan() noexcept {
    return {true, true, true, true, true, true, true};
}

struct WalkAnimWritePlan {
    float speedO{};
    float speed{};
    bool  writePos{};
    float pos{};
};

[[nodiscard]] inline bool isFiniteWalkAnimPlan(WalkAnimWritePlan const& plan) noexcept {
    return std::isfinite(plan.speedO)
        && (!plan.writePos || (std::isfinite(plan.speed) && std::isfinite(plan.pos)));
}

[[nodiscard]] inline std::optional<WalkAnimWritePlan> makeWalkAnimPlan(
    bool                                            hasValidPose,
    std::optional<EntityWalkAnimationSample> const& walk,
    float                                           savedSpeed,
    bool                                            paused
) noexcept {
    if (hasValidPose && walk && isFiniteWalkAnimSample(*walk)) {
        return WalkAnimWritePlan{walk->speed, walk->speed, true, walk->pos};
    }
    if (paused && std::isfinite(savedSpeed)) return WalkAnimWritePlan{savedSpeed, savedSpeed, false, 0.0f};
    return std::nullopt;
}

template <class PreviousSpeed, class Speed, class Position>
inline void applyWalkAnimPlan(PreviousSpeed& speedO, Speed& speed, Position& pos, WalkAnimWritePlan const& plan) {
    if (!isFiniteWalkAnimPlan(plan)) return;
    speedO = plan.speedO;
    if (plan.writePos) {
        speed = plan.speed;
        pos   = plan.pos;
    }
}

} // namespace playback::core::replay
