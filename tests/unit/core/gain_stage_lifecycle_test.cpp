#include "playback/core/audio/GainStageLifecycle.h"

#include <array>
#include <cstdint>
#include <limits>

#include "testing/test_framework.h"

namespace playback::core::audio {
namespace {

using OwnerSystemStatus = GainStageLifecycle::OwnerSystemStatus;

void expectDecision(GainStageDecision decision, GainStageAction action, std::uint64_t generation) {
    EXPECT_EQ(decision.action, action);
    EXPECT_EQ(decision.expectedGeneration, generation);
}

TEST(GainStageLifecycleTest, AttachRequiresLiveGenerationAndApis) {
    GainStageLifecycle stage;
    expectDecision(stage.planApply(false, 7, true, true), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 0, true, true), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 7, true, false), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Detached);
    expectDecision(stage.planApply(true, 7, true, true), GainStageAction::Attach, 7);
    stage.onAttached(7);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 7u);
    expectDecision(stage.planApply(true, 7, true, true), GainStageAction::None, 0);
}

TEST(GainStageLifecycleTest, GainOnlyUpdatesStillForgetStaleOwnership) {
    GainStageLifecycle stage;
    stage.setTargetGain(0.25f);
    expectDecision(stage.planApply(true, 3, false, true), GainStageAction::None, 0);
    EXPECT_FLOAT_EQ(stage.targetGain(), 0.25f);
    stage.onAttached(3);
    stage.setTargetGain(0.75f);
    expectDecision(stage.planApply(true, 3, false, true), GainStageAction::None, 0);
    expectDecision(stage.planApply(false, 3, false, true), GainStageAction::Forget, 3);
    expectDecision(stage.planApply(true, 0, false, true), GainStageAction::Forget, 3);
    expectDecision(stage.planApply(true, 4, false, false), GainStageAction::Forget, 3);
    stage.onDetachedOrForgotten();
    EXPECT_FLOAT_EQ(stage.targetGain(), 0.75f);
}

TEST(GainStageLifecycleTest, ReusedSystemAddressRequiresForgetBeforeReattach) {
    GainStageLifecycle stage;
    stage.onAttached(11);
    expectDecision(stage.planApply(true, 12, true, true), GainStageAction::Forget, 11);
    EXPECT_EQ(stage.ownerGeneration(), 11u);
    stage.onDetachedOrForgotten();
    EXPECT_EQ(stage.state(), GainStageState::Detached);
    EXPECT_EQ(stage.ownerGeneration(), 0u);
    expectDecision(stage.planApply(true, 12, true, true), GainStageAction::Attach, 12);
}

TEST(GainStageLifecycleTest, SwitchingSystemsDetachesLiveOwnerBeforeAttachingCurrentSystem) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planApply(true, 2, true, true, true, false), GainStageAction::Detach, 1);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
    stage.onDetachedOrForgotten();
    expectDecision(stage.planApply(true, 2, true, true), GainStageAction::Attach, 2);
}

TEST(GainStageLifecycleTest, GainOnlySwitchPreservesAttachmentWhenOriginalSystemReturns) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    stage.setTargetGain(0.25f);
    expectDecision(stage.planApply(true, 2, false, true, true, false), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);

    stage.setTargetGain(0.75f);
    expectDecision(stage.planApply(true, 1, true, true, true, false), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
    EXPECT_FLOAT_EQ(stage.targetGain(), 0.75f);
}

TEST(GainStageLifecycleTest, ResetDetachesLiveOwnerEvenWhenAnotherSystemIsCurrent) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planReset(true, 2, true, false), GainStageAction::Detach, 1);
}

TEST(GainStageLifecycleTest, ApplyAndResetForgetConfirmedReleasedOwner) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planApply(true, 2, true, true, false, true), GainStageAction::Forget, 1);
    expectDecision(stage.planApply(true, 2, false, true, false, true), GainStageAction::Forget, 1);
    expectDecision(stage.planReset(true, 2, false, true), GainStageAction::Forget, 1);
}

TEST(GainStageLifecycleTest, UnknownOwnerLivenessBlocksReattachmentUntilReset) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planApply(true, 2, true, true, false, false), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 2, false, true, false, false), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
    expectDecision(stage.planReset(true, 2, false, false), GainStageAction::Forget, 1);
}

TEST(GainStageLifecycleTest, ReleasingOwnerKeepsAttachmentAcrossApplyAndReset) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planApply(true, 2, true, true, OwnerSystemStatus::Releasing), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 2, false, true, OwnerSystemStatus::Releasing), GainStageAction::None, 0);
    expectDecision(stage.planReset(true, 2, OwnerSystemStatus::Releasing), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
}

TEST(GainStageLifecycleTest, ReleaseRollbackAllowsInPlaceUpdateAndDetachOnOriginalGeneration) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planReset(false, 0, OwnerSystemStatus::Releasing), GainStageAction::None, 0);

    stage.setTargetGain(0.75f);
    expectDecision(stage.planApply(true, 1, true, true, OwnerSystemStatus::Live), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
    EXPECT_FLOAT_EQ(stage.targetGain(), 0.75f);
    expectDecision(stage.planReset(true, 1, OwnerSystemStatus::Live), GainStageAction::Detach, 1);
}

TEST(GainStageLifecycleTest, ConfirmedReleaseAfterPendingResetForgetsOriginalAttachment) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planReset(false, 0, OwnerSystemStatus::Releasing), GainStageAction::None, 0);

    constexpr auto released = OwnerSystemStatus::ConfirmedReleased;
    expectDecision(stage.planApply(false, 0, true, true, released), GainStageAction::Forget, 1);
    expectDecision(stage.planApply(false, 0, false, true, released), GainStageAction::Forget, 1);
    expectDecision(stage.planReset(false, 0, released), GainStageAction::Forget, 1);
}

TEST(GainStageLifecycleTest, UnhookedOwnerKeepsAttachmentUntilReset) {
    GainStageLifecycle stage;
    stage.onAttached(1);
    expectDecision(stage.planApply(true, 2, true, true, OwnerSystemStatus::Unhooked), GainStageAction::None, 0);
    EXPECT_EQ(stage.state(), GainStageState::Attached);
    EXPECT_EQ(stage.ownerGeneration(), 1u);
    expectDecision(stage.planReset(true, 2, OwnerSystemStatus::Unhooked), GainStageAction::Forget, 1);
}

TEST(GainStageLifecycleTest, FailedAttachRetriesOnlyOnNewGenerationOrReset) {
    GainStageLifecycle stage;
    stage.onAttachFailed(8);
    EXPECT_EQ(stage.state(), GainStageState::Failed);
    expectDecision(stage.planApply(true, 8, true, true), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 9, false, true), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 9, true, false), GainStageAction::None, 0);
    expectDecision(stage.planApply(true, 9, true, true), GainStageAction::Attach, 9);
    stage.onAttachFailed(9);
    expectDecision(stage.planApply(true, 9, true, true), GainStageAction::None, 0);
    stage.setTargetGain(0.0f);
    expectDecision(stage.planReset(true, 9), GainStageAction::None, 0);
    EXPECT_FLOAT_EQ(stage.targetGain(), 1.0f);
    EXPECT_EQ(stage.state(), GainStageState::Detached);
    EXPECT_EQ(stage.ownerGeneration(), 0u);
    expectDecision(stage.planApply(true, 9, true, true), GainStageAction::Attach, 9);
}

TEST(GainStageLifecycleTest, ResetDetachesOnlyTheLiveOwner) {
    GainStageLifecycle stage;
    stage.onAttached(5);
    stage.setTargetGain(0.5f);
    expectDecision(stage.planReset(false, 5), GainStageAction::Forget, 5);
    EXPECT_FLOAT_EQ(stage.targetGain(), 1.0f);
    expectDecision(stage.planReset(true, 0), GainStageAction::Forget, 5);
    expectDecision(stage.planReset(true, 6), GainStageAction::Forget, 5);
    expectDecision(stage.planReset(true, 5), GainStageAction::Detach, 5);
    stage.onDetachedOrForgotten();
    expectDecision(stage.planReset(true, 5), GainStageAction::None, 0);
}

TEST(GainRampStateTest, IndependentRampsStartAtUnityAndAdvanceOncePerFrame) {
    GainRampState down;
    GainRampState up;
    down.setTarget(0.995f);
    up.setTarget(1.5f);
    EXPECT_FLOAT_EQ(down.current, 1.0f);
    EXPECT_FLOAT_EQ(up.current, 1.0f);

    std::array<float, 4> stereo{1.0f, -1.0f, 1.0f, -1.0f};
    down.applyBlock(stereo.data(), stereo.data(), 2, 2);
    EXPECT_NEAR(stereo[0], 0.998f, 1e-6f);
    EXPECT_NEAR(stereo[1], -0.998f, 1e-6f);
    EXPECT_NEAR(stereo[2], 0.996f, 1e-6f);
    EXPECT_NEAR(stereo[3], -0.996f, 1e-6f);
    EXPECT_FLOAT_EQ(up.current, 1.0f);

    std::array<float, 2> const mono{1.0f, 1.0f};
    std::array<float, 2>       output{};
    up.applyBlock(mono.data(), output.data(), 2, 1);
    EXPECT_NEAR(output[0], 1.002f, 1e-6f);
    EXPECT_NEAR(output[1], 1.004f, 1e-6f);
    EXPECT_NEAR(down.current, 0.996f, 1e-6f);
    down.applyBlock(mono.data(), output.data(), 2, 1);
    EXPECT_FLOAT_EQ(output[0], 0.995f);
    EXPECT_FLOAT_EQ(output[1], 0.995f);
    EXPECT_NEAR(up.current, 1.004f, 1e-6f);
}

TEST(GainRampStateTest, InvalidTargetsAndBlocksCannotCorruptMixerState) {
    GainRampState ramp;
    for (float gain : {-1.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
        ramp.setTarget(gain);
        EXPECT_FLOAT_EQ(ramp.target.load(), 0.0f);
    }
    float sample = 0.5f;
    ramp.applyBlock(nullptr, &sample, 1, 1);
    ramp.applyBlock(&sample, nullptr, 1, 1);
    ramp.applyBlock(&sample, &sample, 1, 0);
    ramp.applyBlock(&sample, &sample, 1, -1);
    ramp.applyBlock(&sample, &sample, 0, 1);
    EXPECT_FLOAT_EQ(ramp.current, 1.0f);
    EXPECT_FLOAT_EQ(sample, 0.5f);
}

} // namespace
} // namespace playback::core::audio
