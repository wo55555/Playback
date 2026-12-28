#include "playback/core/replay/ActorPoseWritePlan.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

constexpr float lerpFloat(float prev, float cur, float alpha) noexcept { return prev + (cur - prev) * alpha; }

struct AndroidVec3 {
    float x{};
    float y{};
    float z{};
};

struct AndroidVec2 {
    float x{};
    float y{};
};

struct StateVectorData {
    AndroidVec3 pos{};
    AndroidVec3 posPrev{};
    AndroidVec3 posDelta{};
};

struct ActorRotationData {
    float pitch{};
    float yaw{};
    float prevPitch{};
    float prevYaw{};
};

struct HeadBodyRotData {
    float cur{};
    float prev{};
};

struct MovementInterpolatorData {
    AndroidVec3 pos{};
    AndroidVec2 rot{};
    float       headYaw{};
    int32_t     posSteps{};
    int32_t     rotSteps{};
    int32_t     headYawSteps{};
    uint8_t     isActive{};
    uint8_t     pad[3]{};
};

struct MobWalkAnimationData {
    uint32_t pad0{};
    float    walkAnimSpeedO{};
    float    walkAnimSpeed{};
    float    walkAnimPos{};
    uint32_t pad1{};
};

struct FakeAndroidActor {
    StateVectorData          state{};
    AndroidVec3              renderPosition{};
    ActorRotationData        rotation{};
    AndroidVec2              renderRotation{};
    HeadBodyRotData          head{};
    HeadBodyRotData          body{};
    MovementInterpolatorData movement{};
    MobWalkAnimationData     walkAnim{};

    [[nodiscard]] ActorPoseSnapshot snapshot() const noexcept {
        return {
            {state.pos.x, state.pos.y, state.pos.z},
            {state.posDelta.x, state.posDelta.y, state.posDelta.z},
            {rotation.pitch, rotation.yaw},
            head.cur,
            body.cur,
        };
    }

    void applyPose(ActorPoseWrite const& plan) noexcept {
        if (plan.writePos) {
            AndroidVec3 const pos{plan.pos.x, plan.pos.y, plan.pos.z};
            state          = {pos, {plan.posPrev.x, plan.posPrev.y, plan.posPrev.z}, {plan.posDelta.x, plan.posDelta.y, plan.posDelta.z}};
            renderPosition = pos;
        }
        rotation       = {plan.rot.pitch, plan.rot.yaw, plan.rotPrev.pitch, plan.rotPrev.yaw};
        renderRotation = {plan.rot.pitch, plan.rot.yaw};
        head           = {plan.head, plan.headO};
        body           = {plan.body, plan.bodyO};
    }

    void applyInterp(InterpWrite const& plan) noexcept {
        if (plan.writePos) {
            movement     = {};
            movement.pos = {plan.pos.x, plan.pos.y, plan.pos.z};
        }
        movement.rot     = {plan.rot.pitch, plan.rot.yaw};
        movement.headYaw = plan.headYaw;
        if (plan.clearPosSteps) movement.posSteps = 0;
        if (plan.clearRotAndHeadSteps) movement.rotSteps = movement.headYawSteps = 0;
        if (plan.clearActive) movement.isActive = 0;
    }

    void applyRenderPose(RenderPoseWritePlan const& plan) noexcept {
        applyPose(plan);
        applyInterp(plan.interp);
    }

    void applyRenderFreeze(RenderFreezeWritePlan const& plan) noexcept {
        applyPose(plan);
        if (plan.clearInterpStepsOnly) {
            movement.posSteps = movement.rotSteps = movement.headYawSteps = 0;
            movement.isActive                                             = 0;
        }
    }

    void applyTickMove(TickMoveWritePlan const& plan) noexcept {
        applyPose(plan);
        applyInterp(plan.interp);
    }

    void applyReset(ResetWritePlan const& plan) noexcept {
        applyPose(plan.render);
        if (plan.zeroPosDelta) state.posDelta = {};
        applyInterp({true, true, plan.interpPos, plan.interpRot, plan.interpHeadYaw, true, true});
    }

    void applyWalkAnim(WalkAnimWritePlan const& plan) noexcept {
        applyWalkAnimPlan(walkAnim.walkAnimSpeedO, walkAnim.walkAnimSpeed, walkAnim.walkAnimPos, plan);
    }
};

struct WinVec3 {
    float x{};
    float y{};
    float z{};
};

struct WinVec2 {
    float pitch{};
    float yaw{};
};

struct FakeWindowsActor {
    WinVec3 mPos{};
    WinVec3 mPosPrev{};
    WinVec3 mPosDelta{};
    WinVec3 mRenderPosition{};
    WinVec2 mRot{};
    WinVec2 mRotPrev{};
    WinVec2 mRenderRotation{};
    float   mYHeadRot{};
    float   mYHeadRotO{};
    float   mYBodyRot{};
    float   mYBodyRotO{};
    WinVec3 mInterpPos{};
    WinVec2 mInterpRot{};
    float   mInterpHeadYaw{};
    int32_t mPositionSteps{};
    int32_t mRotationSteps{};
    int32_t mHeadYawSteps{};
    float   mWalkAnimSpeedO{};
    float   mWalkAnimSpeed{};
    float   mWalkAnimPos{};

    [[nodiscard]] ActorPoseSnapshot snapshot() const noexcept {
        return {
            {mPos.x, mPos.y, mPos.z},
            {mPosDelta.x, mPosDelta.y, mPosDelta.z},
            {mRot.pitch, mRot.yaw},
            mYHeadRot,
            mYBodyRot,
        };
    }

    void applyPose(ActorPoseWrite const& plan) noexcept {
        if (plan.writePos) {
            mPos            = {plan.pos.x, plan.pos.y, plan.pos.z};
            mPosPrev        = {plan.posPrev.x, plan.posPrev.y, plan.posPrev.z};
            mPosDelta       = {plan.posDelta.x, plan.posDelta.y, plan.posDelta.z};
            mRenderPosition = mPos;
        }
        mRot            = {plan.rot.pitch, plan.rot.yaw};
        mRotPrev        = {plan.rotPrev.pitch, plan.rotPrev.yaw};
        mRenderRotation = mRot;
        mYHeadRot       = plan.head;
        mYHeadRotO      = plan.headO;
        mYBodyRot       = plan.body;
        mYBodyRotO      = plan.bodyO;
    }

    void applyInterp(InterpWrite const& plan) noexcept {
        if (plan.writePos) mInterpPos = {plan.pos.x, plan.pos.y, plan.pos.z};
        mInterpRot     = {plan.rot.pitch, plan.rot.yaw};
        mInterpHeadYaw = plan.headYaw;
        if (plan.clearPosSteps) mPositionSteps = 0;
        if (plan.clearRotAndHeadSteps) {
            mRotationSteps = 0;
            mHeadYawSteps  = 0;
        }
    }

    void applyRenderPose(RenderPoseWritePlan const& plan) noexcept {
        applyPose(plan);
        applyInterp(plan.interp);
    }

    void applyRenderFreeze(RenderFreezeWritePlan const& plan) noexcept {
        applyPose(plan);
        if (plan.clearInterpStepsOnly) {
            mPositionSteps = 0;
            mRotationSteps = 0;
            mHeadYawSteps  = 0;
        }
    }

    void applyTickMove(TickMoveWritePlan const& plan) noexcept {
        applyPose(plan);
        applyInterp(plan.interp);
    }

    void applyReset(ResetWritePlan const& plan) noexcept {
        applyPose(plan.render);
        if (plan.zeroPosDelta) mPosDelta = {};
        applyInterp({true, true, plan.interpPos, plan.interpRot, plan.interpHeadYaw, true, true});
    }

    void applyWalkAnim(WalkAnimWritePlan const& plan) noexcept {
        applyWalkAnimPlan(mWalkAnimSpeedO, mWalkAnimSpeed, mWalkAnimPos, plan);
    }
};

template <class T>
class ScopedRestore {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    explicit ScopedRestore(T& target) noexcept : mTarget(&target), mSaved(target) {}
    ScopedRestore(ScopedRestore const&)            = delete;
    ScopedRestore& operator=(ScopedRestore const&) = delete;
    ~ScopedRestore() noexcept { std::memcpy(mTarget, &mSaved, sizeof(T)); }

private:
    T* mTarget;
    T  mSaved;
};

FakeAndroidActor seedAndroidActor() noexcept {
    FakeAndroidActor actor{};
    actor.state          = {{10.0f, 20.0f, 30.0f}, {6.0f, 15.0f, 24.0f}, {1.25f, -0.5f, 2.75f}};
    actor.renderPosition = {10.5f, 20.5f, 30.5f};
    actor.rotation       = {12.0f, 44.0f, 3.0f, 28.0f};
    actor.renderRotation = {11.0f, 43.0f};
    actor.head           = {55.0f, 35.0f};
    actor.body           = {48.0f, 30.0f};
    actor.movement       = {{8.0f, 18.0f, 28.0f}, {9.0f, 39.0f}, 50.0f, 4, 5, 6, 1, {0x11, 0x22, 0x33}};
    actor.walkAnim       = {0xCAFEBABEu, 0.2f, 0.7f, 3.4f, 0xDEADBEEFu};
    return actor;
}

FakeWindowsActor seedWindowsActor() noexcept {
    FakeWindowsActor actor{};
    actor.mPos            = {10.0f, 20.0f, 30.0f};
    actor.mPosPrev        = {6.0f, 15.0f, 24.0f};
    actor.mPosDelta       = {1.25f, -0.5f, 2.75f};
    actor.mRenderPosition = {10.5f, 20.5f, 30.5f};
    actor.mRot            = {12.0f, 44.0f};
    actor.mRotPrev        = {3.0f, 28.0f};
    actor.mRenderRotation = {11.0f, 43.0f};
    actor.mYHeadRot       = 55.0f;
    actor.mYHeadRotO      = 35.0f;
    actor.mYBodyRot       = 48.0f;
    actor.mYBodyRotO      = 30.0f;
    actor.mInterpPos      = {8.0f, 18.0f, 28.0f};
    actor.mInterpRot      = {9.0f, 39.0f};
    actor.mInterpHeadYaw  = 50.0f;
    actor.mPositionSteps  = 4;
    actor.mRotationSteps  = 5;
    actor.mHeadYawSteps   = 6;
    actor.mWalkAnimSpeedO = 0.2f;
    actor.mWalkAnimSpeed  = 0.7f;
    actor.mWalkAnimPos    = 3.4f;
    return actor;
}

TEST(ActorPoseWritePlanTest, RenderPoseSyncsBothPlatformsAndPreservesCallerDelta) {
    EntityRenderPose const     target{{100.0f, 64.5f, -25.0f}, -15.0f, 120.0f, 132.0f, 118.0f};
    EntityRenderPosition const callerDelta{0.35f, -0.08f, 0.9f};

    auto const writePlan = makeRenderPosePlan(true, target, callerDelta);
    EXPECT_TRUE(writePlan.writePos);
    EXPECT_TRUE(writePlan.syncAabb);
    EXPECT_TRUE(writePlan.interp.writePos);
    EXPECT_TRUE(writePlan.interp.clearPosSteps);
    EXPECT_TRUE(writePlan.interp.clearRotAndHeadSteps);
    EXPECT_TRUE(writePlan.interp.clearActive);

    auto android = seedAndroidActor();
    auto windows = seedWindowsActor();
    android.applyRenderPose(writePlan);
    windows.applyRenderPose(writePlan);

    for (float const alpha : {0.0f, 0.25f, 0.5f, 1.0f}) {
        EXPECT_FLOAT_EQ(lerpFloat(android.state.posPrev.x, android.state.pos.x, alpha), target.position.x);
        EXPECT_FLOAT_EQ(lerpFloat(android.state.posPrev.y, android.state.pos.y, alpha), target.position.y);
        EXPECT_FLOAT_EQ(lerpFloat(android.state.posPrev.z, android.state.pos.z, alpha), target.position.z);
        EXPECT_FLOAT_EQ(lerpFloat(android.rotation.prevPitch, android.rotation.pitch, alpha), target.pitch);
        EXPECT_FLOAT_EQ(lerpFloat(android.rotation.prevYaw, android.rotation.yaw, alpha), target.yaw);
        EXPECT_FLOAT_EQ(lerpFloat(android.head.prev, android.head.cur, alpha), target.headYaw);
        EXPECT_FLOAT_EQ(lerpFloat(android.body.prev, android.body.cur, alpha), target.bodyYaw);

        EXPECT_FLOAT_EQ(lerpFloat(windows.mPosPrev.x, windows.mPos.x, alpha), target.position.x);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mPosPrev.y, windows.mPos.y, alpha), target.position.y);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mPosPrev.z, windows.mPos.z, alpha), target.position.z);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mRotPrev.pitch, windows.mRot.pitch, alpha), target.pitch);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mRotPrev.yaw, windows.mRot.yaw, alpha), target.yaw);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mYHeadRotO, windows.mYHeadRot, alpha), target.headYaw);
        EXPECT_FLOAT_EQ(lerpFloat(windows.mYBodyRotO, windows.mYBodyRot, alpha), target.bodyYaw);
    }

    // Caller-supplied posDelta must be preserved, neither zeroed nor derived from stale posPrev.
    EXPECT_FLOAT_EQ(android.state.posDelta.x, callerDelta.x);
    EXPECT_FLOAT_EQ(android.state.posDelta.y, callerDelta.y);
    EXPECT_FLOAT_EQ(android.state.posDelta.z, callerDelta.z);
    EXPECT_FLOAT_EQ(windows.mPosDelta.x, callerDelta.x);
    EXPECT_FLOAT_EQ(windows.mPosDelta.y, callerDelta.y);
    EXPECT_FLOAT_EQ(windows.mPosDelta.z, callerDelta.z);

    EXPECT_FLOAT_EQ(android.movement.pos.x, target.position.x);
    EXPECT_FLOAT_EQ(android.movement.rot.y, target.yaw);
    EXPECT_FLOAT_EQ(android.movement.headYaw, target.headYaw);
    EXPECT_EQ(android.movement.posSteps, 0);
    EXPECT_EQ(android.movement.rotSteps, 0);
    EXPECT_EQ(android.movement.headYawSteps, 0);
    EXPECT_EQ(android.movement.isActive, 0u);

    EXPECT_FLOAT_EQ(windows.mInterpPos.z, target.position.z);
    EXPECT_FLOAT_EQ(windows.mInterpRot.pitch, target.pitch);
    EXPECT_FLOAT_EQ(windows.mInterpHeadYaw, target.headYaw);
    EXPECT_EQ(windows.mPositionSteps, 0);
    EXPECT_EQ(windows.mRotationSteps, 0);
    EXPECT_EQ(windows.mHeadYawSteps, 0);

    // writePos = false keeps state, renderPosition and interp.pos untouched while syncing rotations.
    auto const origAndroid = seedAndroidActor();
    auto const origWindows = seedWindowsActor();
    auto       rotOnlyA    = origAndroid;
    auto       rotOnlyW    = origWindows;
    auto const rotOnlyPlan = makeRenderPosePlan(false, target, callerDelta);
    EXPECT_FALSE(rotOnlyPlan.writePos);
    EXPECT_FALSE(rotOnlyPlan.syncAabb);
    EXPECT_FALSE(rotOnlyPlan.interp.writePos);
    EXPECT_FALSE(rotOnlyPlan.interp.clearPosSteps);
    EXPECT_TRUE(rotOnlyPlan.interp.clearRotAndHeadSteps);
    EXPECT_TRUE(rotOnlyPlan.interp.clearActive);

    rotOnlyA.applyRenderPose(rotOnlyPlan);
    rotOnlyW.applyRenderPose(rotOnlyPlan);

    EXPECT_EQ(std::memcmp(&rotOnlyA.state, &origAndroid.state, sizeof(StateVectorData)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyA.renderPosition, &origAndroid.renderPosition, sizeof(AndroidVec3)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyA.movement.pos, &origAndroid.movement.pos, sizeof(AndroidVec3)), 0);
    EXPECT_EQ(rotOnlyA.movement.posSteps, origAndroid.movement.posSteps);
    EXPECT_EQ(rotOnlyA.movement.rotSteps, 0);
    EXPECT_EQ(rotOnlyA.movement.headYawSteps, 0);
    EXPECT_EQ(rotOnlyA.movement.isActive, 0u);
    EXPECT_FLOAT_EQ(rotOnlyA.rotation.yaw, target.yaw);
    EXPECT_FLOAT_EQ(rotOnlyA.rotation.prevYaw, target.yaw);
    EXPECT_FLOAT_EQ(rotOnlyA.head.prev, target.headYaw);
    EXPECT_FLOAT_EQ(rotOnlyA.body.prev, target.bodyYaw);

    EXPECT_EQ(std::memcmp(&rotOnlyW.mPos, &origWindows.mPos, sizeof(WinVec3)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyW.mPosPrev, &origWindows.mPosPrev, sizeof(WinVec3)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyW.mPosDelta, &origWindows.mPosDelta, sizeof(WinVec3)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyW.mRenderPosition, &origWindows.mRenderPosition, sizeof(WinVec3)), 0);
    EXPECT_EQ(std::memcmp(&rotOnlyW.mInterpPos, &origWindows.mInterpPos, sizeof(WinVec3)), 0);
    EXPECT_EQ(rotOnlyW.mPositionSteps, origWindows.mPositionSteps);
    EXPECT_EQ(rotOnlyW.mRotationSteps, 0);
    EXPECT_EQ(rotOnlyW.mHeadYawSteps, 0);
    EXPECT_FLOAT_EQ(rotOnlyW.mRot.pitch, target.pitch);
    EXPECT_FLOAT_EQ(rotOnlyW.mRotPrev.pitch, target.pitch);
    EXPECT_FLOAT_EQ(rotOnlyW.mYHeadRotO, target.headYaw);
    EXPECT_FLOAT_EQ(rotOnlyW.mYBodyRotO, target.bodyYaw);
}

TEST(ActorPoseWritePlanTest, RenderFreezePinsPrevToCurrentAndPreservesPosDelta) {
    auto       android = seedAndroidActor();
    auto       windows = seedWindowsActor();
    auto const origA   = android;
    auto const origW   = windows;

    auto const planA = makeRenderFreezePlan(android.snapshot());
    auto const planW = makeRenderFreezePlan(windows.snapshot());
    EXPECT_TRUE(planA.writePos);
    EXPECT_TRUE(planA.clearInterpStepsOnly);
    EXPECT_TRUE(planW.clearInterpStepsOnly);

    android.applyRenderFreeze(planA);
    windows.applyRenderFreeze(planW);

    EXPECT_FLOAT_EQ(android.state.posPrev.x, origA.state.pos.x);
    EXPECT_FLOAT_EQ(android.state.posPrev.y, origA.state.pos.y);
    EXPECT_FLOAT_EQ(android.state.posPrev.z, origA.state.pos.z);
    EXPECT_FLOAT_EQ(android.state.posDelta.x, origA.state.posDelta.x);
    EXPECT_FLOAT_EQ(android.state.posDelta.y, origA.state.posDelta.y);
    EXPECT_FLOAT_EQ(android.state.posDelta.z, origA.state.posDelta.z);
    EXPECT_FLOAT_EQ(android.rotation.prevPitch, origA.rotation.pitch);
    EXPECT_FLOAT_EQ(android.rotation.prevYaw, origA.rotation.yaw);
    EXPECT_FLOAT_EQ(android.head.prev, origA.head.cur);
    EXPECT_FLOAT_EQ(android.body.prev, origA.body.cur);
    EXPECT_EQ(android.movement.posSteps, 0);
    EXPECT_EQ(android.movement.rotSteps, 0);
    EXPECT_EQ(android.movement.headYawSteps, 0);
    EXPECT_EQ(android.movement.isActive, 0u);
    EXPECT_EQ(std::memcmp(&android.movement.pos, &origA.movement.pos, sizeof(AndroidVec3)), 0);

    EXPECT_FLOAT_EQ(windows.mPosPrev.x, origW.mPos.x);
    EXPECT_FLOAT_EQ(windows.mPosDelta.y, origW.mPosDelta.y);
    EXPECT_FLOAT_EQ(windows.mRotPrev.yaw, origW.mRot.yaw);
    EXPECT_FLOAT_EQ(windows.mYHeadRotO, origW.mYHeadRot);
    EXPECT_FLOAT_EQ(windows.mYBodyRotO, origW.mYBodyRot);
    EXPECT_EQ(windows.mPositionSteps, 0);
    EXPECT_EQ(windows.mRotationSteps, 0);
    EXPECT_EQ(windows.mHeadYawSteps, 0);
    EXPECT_EQ(std::memcmp(&windows.mInterpPos, &origW.mInterpPos, sizeof(WinVec3)), 0);
}

TEST(ActorPoseWritePlanTest, TickMoveHandlesDeltaAndRotationPrevPolicies) {
    EntityRenderPosition const nextPos{14.0f, 22.5f, 29.0f};
    EntityRenderPosition const prevPos{11.0f, 20.0f, 30.0f};
    ActorRot const             nextRot{-5.0f, 90.0f};
    float const                nextHead = 95.0f;
    float const                nextBody = 88.0f;

    auto const origA = seedAndroidActor();
    auto const origW = seedWindowsActor();
    auto const snapA = origA.snapshot();
    auto const snapW = origW.snapshot();

    // writePos = true, SnapToCurrent: delta = pos - prevPos, *Prev = cur.
    {
        auto       a    = origA;
        auto       w    = origW;
        auto const plan = makeTickMovePlan(true, nextPos, prevPos, nextRot, nextHead, nextBody, snapA, RotationPrevPolicy::SnapToCurrent);
        EXPECT_TRUE(plan.syncAabb);
        EXPECT_TRUE(plan.interp.clearActive);
        a.applyTickMove(plan);
        w.applyTickMove(plan);

        EXPECT_FLOAT_EQ(a.state.posDelta.x, nextPos.x - prevPos.x);
        EXPECT_FLOAT_EQ(a.state.posDelta.y, nextPos.y - prevPos.y);
        EXPECT_FLOAT_EQ(a.state.posDelta.z, nextPos.z - prevPos.z);
        EXPECT_FLOAT_EQ(a.rotation.prevPitch, nextRot.pitch);
        EXPECT_FLOAT_EQ(a.rotation.prevYaw, nextRot.yaw);
        EXPECT_FLOAT_EQ(a.head.prev, nextHead);
        EXPECT_FLOAT_EQ(a.body.prev, nextBody);
        EXPECT_EQ(a.movement.isActive, 0u);

        EXPECT_FLOAT_EQ(w.mPosDelta.x, nextPos.x - prevPos.x);
        EXPECT_FLOAT_EQ(w.mRotPrev.yaw, nextRot.yaw);
        EXPECT_FLOAT_EQ(w.mYHeadRotO, nextHead);
        EXPECT_FLOAT_EQ(w.mYBodyRotO, nextBody);
    }

    // writePos = true, KeepPrevious: delta = pos - prevPos, *Prev keeps prevSnap rotations.
    {
        auto       a    = origA;
        auto       w    = origW;
        auto const plan = makeTickMovePlan(true, nextPos, prevPos, nextRot, nextHead, nextBody, snapA, RotationPrevPolicy::KeepPrevious);
        a.applyTickMove(plan);
        w.applyTickMove(plan);

        EXPECT_FLOAT_EQ(a.state.posDelta.x, nextPos.x - prevPos.x);
        EXPECT_FLOAT_EQ(a.rotation.pitch, nextRot.pitch);
        EXPECT_FLOAT_EQ(a.rotation.prevPitch, snapA.rot.pitch);
        EXPECT_FLOAT_EQ(a.rotation.prevYaw, snapA.rot.yaw);
        EXPECT_FLOAT_EQ(a.head.prev, snapA.headYaw);
        EXPECT_FLOAT_EQ(a.body.prev, snapA.bodyYaw);

        EXPECT_FLOAT_EQ(w.mPosDelta.z, nextPos.z - prevPos.z);
        EXPECT_FLOAT_EQ(w.mRotPrev.pitch, snapW.rot.pitch);
        EXPECT_FLOAT_EQ(w.mRotPrev.yaw, snapW.rot.yaw);
        EXPECT_FLOAT_EQ(w.mYHeadRotO, snapW.headYaw);
        EXPECT_FLOAT_EQ(w.mYBodyRotO, snapW.bodyYaw);
    }

    // writePos = false, KeepPrevious: posDelta stays prevSnap.posDelta, position untouched, interp stays active.
    {
        auto       a    = origA;
        auto       w    = origW;
        auto const plan = makeTickMovePlan(false, nextPos, prevPos, nextRot, nextHead, nextBody, snapA, RotationPrevPolicy::KeepPrevious);
        EXPECT_FALSE(plan.syncAabb);
        EXPECT_FALSE(plan.interp.clearActive);
        a.applyTickMove(plan);
        w.applyTickMove(plan);

        EXPECT_EQ(std::memcmp(&a.state, &origA.state, sizeof(StateVectorData)), 0);
        EXPECT_EQ(a.movement.isActive, origA.movement.isActive);
        EXPECT_EQ(a.movement.posSteps, origA.movement.posSteps);
        EXPECT_FLOAT_EQ(a.rotation.prevYaw, snapA.rot.yaw);
        EXPECT_FLOAT_EQ(a.head.prev, snapA.headYaw);
        EXPECT_FLOAT_EQ(a.body.prev, snapA.bodyYaw);

        EXPECT_EQ(std::memcmp(&w.mPosDelta, &origW.mPosDelta, sizeof(WinVec3)), 0);
        EXPECT_EQ(w.mPositionSteps, origW.mPositionSteps);
        EXPECT_FLOAT_EQ(w.mRotPrev.yaw, snapW.rot.yaw);
        EXPECT_FLOAT_EQ(w.mYHeadRotO, snapW.headYaw);
        EXPECT_FLOAT_EQ(w.mYBodyRotO, snapW.bodyYaw);
    }
}

TEST(ActorPoseWritePlanTest, ResetPlanZerosPosDeltaAndStoresSavedInterpHeadYaw) {
    auto       android = seedAndroidActor();
    auto       windows = seedWindowsActor();
    auto const snapA   = android.snapshot();
    auto const snapW   = windows.snapshot();
    float const savedInterpHeadYaw = -123.5f;

    auto const resetA = makeResetPlan(snapA, savedInterpHeadYaw);
    auto const resetW = makeResetPlan(snapW, savedInterpHeadYaw);
    EXPECT_TRUE(resetA.zeroPosDelta);
    EXPECT_TRUE(resetW.zeroPosDelta);
    EXPECT_FLOAT_EQ(resetA.interpHeadYaw, savedInterpHeadYaw);
    EXPECT_FLOAT_EQ(resetA.render.posDelta.x, snapA.posDelta.x);

    android.applyReset(resetA);
    windows.applyReset(resetW);

    // Distinct from render freeze: posDelta is zeroed.
    EXPECT_FLOAT_EQ(android.state.posPrev.x, snapA.pos.x);
    EXPECT_FLOAT_EQ(android.state.posDelta.x, 0.0f);
    EXPECT_FLOAT_EQ(android.state.posDelta.y, 0.0f);
    EXPECT_FLOAT_EQ(android.state.posDelta.z, 0.0f);
    EXPECT_FLOAT_EQ(android.head.cur, snapA.headYaw);
    EXPECT_FLOAT_EQ(android.head.prev, snapA.headYaw);
    EXPECT_FLOAT_EQ(android.movement.headYaw, savedInterpHeadYaw);
    EXPECT_EQ(android.movement.isActive, 0u);

    EXPECT_FLOAT_EQ(windows.mPosPrev.z, snapW.pos.z);
    EXPECT_FLOAT_EQ(windows.mPosDelta.x, 0.0f);
    EXPECT_FLOAT_EQ(windows.mPosDelta.y, 0.0f);
    EXPECT_FLOAT_EQ(windows.mPosDelta.z, 0.0f);
    EXPECT_FLOAT_EQ(windows.mYHeadRot, snapW.headYaw);
    EXPECT_FLOAT_EQ(windows.mYHeadRotO, snapW.headYaw);
    EXPECT_FLOAT_EQ(windows.mInterpHeadYaw, savedInterpHeadYaw);
}

TEST(ActorPoseWritePlanTest, ResetClearPlanClearsMovementAndSynchronizesInterpolation) {
    auto const plan = makeResetClearPlan();
    EXPECT_TRUE(plan.zeroWalkAnim);
    EXPECT_TRUE(plan.zeroMovementThisTick);
    EXPECT_TRUE(plan.syncPosPrev);
    EXPECT_TRUE(plan.syncRotPrev);
    EXPECT_TRUE(plan.syncInterpTarget);
    EXPECT_TRUE(plan.clearInterpSteps);
    EXPECT_TRUE(plan.clearCorrectedFlag);
}

TEST(ActorPoseWritePlanTest, WalkAnimPlanHandlesValidPosePausedAndUnpausedStates) {
    std::optional<EntityWalkAnimationSample> const walk{EntityWalkAnimationSample{0.85f, 12.25f}};
    std::optional<EntityWalkAnimationSample> const noWalk{};

    // Invalid pose while unpaused yields nullopt even with a valid sample.
    EXPECT_FALSE(makeWalkAnimPlan(false, walk, 0.4f, false).has_value());
    EXPECT_FALSE(makeWalkAnimPlan(true, noWalk, 0.4f, false).has_value());

    // Valid pose with walk sample writes speedO, speed, and pos.
    auto const sampled = makeWalkAnimPlan(true, walk, 0.4f, false);
    ASSERT_TRUE(sampled.has_value());
    EXPECT_FLOAT_EQ(sampled->speedO, walk->speed);
    EXPECT_FLOAT_EQ(sampled->speed, walk->speed);
    EXPECT_TRUE(sampled->writePos);
    EXPECT_FLOAT_EQ(sampled->pos, walk->pos);

    auto android = seedAndroidActor();
    auto windows = seedWindowsActor();
    android.applyWalkAnim(*sampled);
    windows.applyWalkAnim(*sampled);
    EXPECT_FLOAT_EQ(android.walkAnim.walkAnimSpeedO, walk->speed);
    EXPECT_FLOAT_EQ(android.walkAnim.walkAnimSpeed, walk->speed);
    EXPECT_FLOAT_EQ(android.walkAnim.walkAnimPos, walk->pos);
    EXPECT_FLOAT_EQ(windows.mWalkAnimSpeedO, walk->speed);
    EXPECT_FLOAT_EQ(windows.mWalkAnimSpeed, walk->speed);
    EXPECT_FLOAT_EQ(windows.mWalkAnimPos, walk->pos);

    // Invalid pose while paused pins speedO = savedSpeed and leaves speed/pos untouched.
    auto       pausedA    = seedAndroidActor();
    auto       pausedW    = seedWindowsActor();
    auto const origA      = pausedA.walkAnim;
    auto const origW      = pausedW;
    auto const pausedPlan = makeWalkAnimPlan(false, walk, 0.625f, true);
    ASSERT_TRUE(pausedPlan.has_value());
    EXPECT_FLOAT_EQ(pausedPlan->speedO, 0.625f);
    EXPECT_FLOAT_EQ(pausedPlan->speed, 0.625f);
    EXPECT_FALSE(pausedPlan->writePos);

    pausedA.applyWalkAnim(*pausedPlan);
    pausedW.applyWalkAnim(*pausedPlan);
    EXPECT_FLOAT_EQ(pausedA.walkAnim.walkAnimSpeedO, 0.625f);
    EXPECT_FLOAT_EQ(pausedA.walkAnim.walkAnimSpeed, origA.walkAnimSpeed);
    EXPECT_FLOAT_EQ(pausedA.walkAnim.walkAnimPos, origA.walkAnimPos);
    EXPECT_FLOAT_EQ(pausedW.mWalkAnimSpeedO, 0.625f);
    EXPECT_FLOAT_EQ(pausedW.mWalkAnimSpeed, origW.mWalkAnimSpeed);
    EXPECT_FLOAT_EQ(pausedW.mWalkAnimPos, origW.mWalkAnimPos);
}

TEST(ActorPoseWritePlanTest, CaptureInterpolationRequiresNoPassengerAndPositivePerFieldSteps) {
    auto const missing = planReplayCaptureInterp(false, false, 1, 1, 1);
    EXPECT_FALSE(missing.position);
    EXPECT_FALSE(missing.rotation);
    EXPECT_FALSE(missing.headYaw);

    auto const passenger = planReplayCaptureInterp(true, true, 1, 1, 1);
    EXPECT_FALSE(passenger.position);
    EXPECT_FALSE(passenger.rotation);
    EXPECT_FALSE(passenger.headYaw);

    for (int pos : {-1, 0, 1}) {
        for (int rot : {-1, 0, 1}) {
            for (int head : {-1, 0, 1}) {
                SCOPED_TRACE(
                    "pos=" + std::to_string(pos) + " rot=" + std::to_string(rot) + " head=" + std::to_string(head)
                );
                auto const plan = planReplayCaptureInterp(true, false, pos, rot, head);
                EXPECT_EQ(plan.position, pos == 1);
                EXPECT_EQ(plan.rotation, rot == 1);
                EXPECT_EQ(plan.headYaw, head == 1);
            }
        }
    }
}

TEST(ActorPoseWritePlanTest, ScopedRestoreRecoversOriginalStructsByteExact) {
    auto       android  = seedAndroidActor();
    auto       windows  = seedWindowsActor();
    auto const expectedA = android;
    auto const expectedW = windows;

    {
        ScopedRestore<FakeAndroidActor> const guardA(android);
        ScopedRestore<FakeWindowsActor> const guardW(windows);

        EntityRenderPose const target{{77.0f, 88.0f, 99.0f}, 21.0f, -33.0f, -44.0f, -22.0f};
        android.applyRenderPose(makeRenderPosePlan(true, target, {3.0f, 4.0f, 5.0f}));
        android.applyRenderFreeze(makeRenderFreezePlan(android.snapshot()));
        android.applyReset(makeResetPlan(android.snapshot(), 17.0f));
        android.applyWalkAnim(*makeWalkAnimPlan(true, EntityWalkAnimationSample{0.9f, 6.0f}, 0.1f, false));

        windows.applyRenderPose(makeRenderPosePlan(true, target, {3.0f, 4.0f, 5.0f}));
        windows.applyRenderFreeze(makeRenderFreezePlan(windows.snapshot()));
        windows.applyReset(makeResetPlan(windows.snapshot(), 17.0f));
        windows.applyWalkAnim(*makeWalkAnimPlan(true, EntityWalkAnimationSample{0.9f, 6.0f}, 0.1f, false));

        EXPECT_NE(std::memcmp(&android, &expectedA, sizeof(FakeAndroidActor)), 0);
        EXPECT_NE(std::memcmp(&windows, &expectedW, sizeof(FakeWindowsActor)), 0);
    }

    EXPECT_EQ(std::memcmp(&android, &expectedA, sizeof(FakeAndroidActor)), 0);
    EXPECT_EQ(std::memcmp(&windows, &expectedW, sizeof(FakeWindowsActor)), 0);
}

} // namespace
} // namespace playback::core::replay
