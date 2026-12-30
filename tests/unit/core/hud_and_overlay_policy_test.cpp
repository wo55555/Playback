#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/editor/graphics/ReplayUILayout.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_set>

#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

TEST(HudAndOverlayPolicyTest, AirShortsPreserveSignedValuesAndRewriteOnlyRuntimeId) {
    for (bool duplicate : {false, true}) {
        for (core::protocol::ActorAir air : {
                 core::protocol::ActorAir{300, 300},
                 core::protocol::ActorAir{299, 300},
                 core::protocol::ActorAir{0, 300},
                 core::protocol::ActorAir{-2, 300},
                 core::protocol::ActorAir{401, 720},
                 core::protocol::ActorAir{0, {}},
                 core::protocol::ActorAir{{}, 720},
             }) {
            auto wire = core::protocol::buildActorAirSetActorData(9, air, duplicate);
            auto update = core::protocol::parseActorAir(wire, duplicate);
            ASSERT_TRUE(update);
            EXPECT_EQ(update->runtimeId, 9u);
            EXPECT_TRUE(update->air == air);
            auto rewritten = core::protocol::buildActorAirSetActorData(128, update->air, duplicate);
            EXPECT_EQ(rewritten.substr(2), wire.substr(1));
            auto local = core::protocol::parseActorAir(rewritten, duplicate);
            ASSERT_TRUE(local);
            EXPECT_EQ(local->runtimeId, 128u);
            EXPECT_TRUE(local->air == air);
            for (std::size_t n = 0; n < wire.size(); ++n)
                EXPECT_FALSE(core::protocol::parseActorAir(std::string_view(wire).substr(0, n), duplicate));
        }
    }
    EXPECT_EQ(core::protocol::buildActorAirSetActorData(1, {300, 300}),
              std::string("\x01\x02\x07\x01\x2c\x01\x2a\x01\x2c\x01\0\0\0", 13));
    EXPECT_TRUE(core::protocol::buildActorAirSetActorData(1, {}).empty());
}

TEST(HudAndOverlayPolicyTest, BreathingOnlyChangesBit35OfCurrentDestinationFlags) {
    constexpr uint64_t breathing = 0x800000000ULL;
    constexpr uint64_t mixed = (1ULL << 14) | (1ULL << 15) | (1ULL << 19) | (1ULL << 34)
                             | (1ULL << 48) | (1ULL << 49);
    for (bool duplicate : {false, true}) {
        for (uint64_t original : {uint64_t{0}, mixed, ~mixed, uint64_t{UINT64_MAX}}) {
            for (bool enabled : {false, true}) {
                core::protocol::ActorAir air{299, 300, enabled};
                auto wire = core::protocol::buildActorAirSetActorData(9, air, duplicate, original);
                auto update = core::protocol::parseActorAir(wire, duplicate);
                ASSERT_TRUE(update);
                EXPECT_TRUE(update->air == air);
                std::string_view items(wire);
                for (unsigned expected : {9u, 3u, 0u, 7u}) {
                    auto field = core::protocol::readVarUInt(items);
                    ASSERT_TRUE(field);
                    EXPECT_EQ(*field, expected);
                }
                if (duplicate) EXPECT_TRUE(core::protocol::readVarUInt(items) == 7u);
                auto encoded = core::protocol::readVarUInt(items);
                ASSERT_TRUE(encoded);
                uint64_t actual = *encoded >> 1;
                if (*encoded & 1) actual = ~actual;
                EXPECT_EQ(actual, enabled ? original | breathing : original & ~breathing);
                EXPECT_EQ(items.front(), 7);
            }
        }
    }
}

TEST(HudAndOverlayPolicyTest, BreathingDeltasPreserveUnknownAndExplicitFalse) {
    for (bool duplicate : {false, true}) {
        core::protocol::ActorAir cached{300, 300, true};
        core::protocol::ActorAir flagsOnly{{}, {}, false};
        EXPECT_TRUE(core::protocol::buildActorAirSetActorData(7, flagsOnly, duplicate).empty());
        auto wire = core::protocol::buildActorAirSetActorData(7, flagsOnly, duplicate, UINT64_MAX);
        auto update = core::protocol::parseActorAir(wire, duplicate);
        ASSERT_TRUE(update);
        EXPECT_TRUE(update->air == flagsOnly);
        cached.merge(update->air);
        wire[2] = 92; // A different Long is not the low flags word.
        EXPECT_FALSE(core::protocol::parseActorAir(wire, duplicate));
        auto shorts = core::protocol::buildActorAirSetActorData(7, {299, 300}, duplicate, UINT64_MAX);
        EXPECT_EQ(shorts, core::protocol::buildActorAirSetActorData(7, {299, 300, true}, duplicate));
        update = core::protocol::parseActorAir(shorts, duplicate);
        ASSERT_TRUE(update);
        EXPECT_FALSE(update->air.breathing.has_value());
        cached.merge(update->air);
        EXPECT_TRUE((cached == core::protocol::ActorAir{299, 300, false}));
    }
}

TEST(HudAndOverlayPolicyTest, AirUpdatesIgnoreUnrelatedItemsAndRejectDamagedTails) {
    for (bool duplicate : {false, true}) {
        core::protocol::PlayerNametagInput input;
        input.candidateName = "recorder";
        input.duplicateDataItemType = duplicate;
        auto packet = [&] {
            return core::protocol::buildPlayerNametagSetActorData(7, core::protocol::encodePlayerNametagMetadata(input));
        };
        EXPECT_FALSE(core::protocol::parseActorAir(packet(), duplicate));
        input.existingLowFlags = -1;
        input.airSupply = 0;
        auto delta = core::protocol::parseActorAir(packet(), duplicate);
        ASSERT_TRUE(delta);
        EXPECT_FALSE(delta->air.airSupplyMax);
        core::protocol::ActorAir cached{299, 720};
        cached.merge(delta->air);
        EXPECT_TRUE((cached == core::protocol::ActorAir{0, 720, true}));
        auto wire = packet();
        wire[wire.size() - 3] = 1; // Declares an integer property without enough bytes for the tick.
        EXPECT_FALSE(core::protocol::parseActorAir(wire, duplicate));
        wire = core::protocol::buildActorAirSetActorData(7, {-2, 300}, duplicate);
        wire[duplicate ? 8 : 7] = '\x7f'; // Unknown second type must invalidate the first short too.
        EXPECT_FALSE(core::protocol::parseActorAir(wire, duplicate));
        wire = core::protocol::buildActorAirSetActorData(7, {299, {}}, duplicate);
        wire[2] = 8;
        EXPECT_FALSE(core::protocol::parseActorAir(wire, duplicate));
        wire = core::protocol::buildActorAirSetActorData(7, {0, {}}, duplicate);
        wire[3] = 0; // A byte at key 7 must not be interpreted as a short.
        if (duplicate) wire[4] = 0;
        wire.pop_back();
        EXPECT_FALSE(core::protocol::parseActorAir(wire, duplicate));
    }
}

TEST(HudAndOverlayPolicyTest, CameraEyeHeightStrictBounds) {
    using core::replay::isCameraSubjectEyeHeightValid;
    using core::replay::resolveCameraSubjectEyeHeight;
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf = std::numeric_limits<float>::infinity();

    for (float eye : {nan, inf, -inf, 0.05f, 64.f}) {
        EXPECT_FALSE(isCameraSubjectEyeHeightValid(eye));
        EXPECT_FLOAT_EQ(resolveCameraSubjectEyeHeight(eye, 2.f), 1.7f);
    }
    EXPECT_TRUE(isCameraSubjectEyeHeightValid(0.051f));
    EXPECT_TRUE(isCameraSubjectEyeHeightValid(63.99f));
    EXPECT_FLOAT_EQ(resolveCameraSubjectEyeHeight(1.62f, 2.f), 1.62f);
    for (float height : {nan, inf, -1.f, 0.f}) {
        EXPECT_FLOAT_EQ(resolveCameraSubjectEyeHeight(0.f, height), 0.f);
    }
}

TEST(HudAndOverlayPolicyTest, CameraSubjectKeyResolution) {
    using core::replay::resolveCameraSubjectKey;
    EXPECT_EQ(resolveCameraSubjectKey("", 42), 42);
    EXPECT_FALSE(resolveCameraSubjectKey("", std::nullopt));
    EXPECT_EQ(resolveCameraSubjectKey("entity:17", std::nullopt), 17);
    EXPECT_EQ(resolveCameraSubjectKey("entity:-7", 42), -7);
    EXPECT_FALSE(resolveCameraSubjectKey("entity:", 42));
    EXPECT_FALSE(resolveCameraSubjectKey("entity:9223372036854775808", 42));
    EXPECT_FALSE(resolveCameraSubjectKey("entity:17x", 42));
    EXPECT_FALSE(resolveCameraSubjectKey("550e8400-e29b-41d4-a716-446655440000", 42));
}

TEST(HudAndOverlayPolicyTest, CameraReadPriorityFovAndSleep) {
    using core::camera::kDefaultCameraFov;
    using core::replay::ReplayCameraReadSource;
    using core::replay::resolveReplayCameraFov;
    using core::replay::resolveReplayCameraReadSource;
    using core::replay::shouldCaptureReplaySleepingView;
    EXPECT_EQ(resolveReplayCameraReadSource(true, true), ReplayCameraReadSource::Renderer);
    EXPECT_EQ(resolveReplayCameraReadSource(true, false), ReplayCameraReadSource::Renderer);
    EXPECT_EQ(resolveReplayCameraReadSource(false, true), ReplayCameraReadSource::Client);
    EXPECT_EQ(resolveReplayCameraReadSource(false, false), ReplayCameraReadSource::Unavailable);

    EXPECT_FLOAT_EQ(resolveReplayCameraFov(85.f, kDefaultCameraFov), 85.f);
    EXPECT_FLOAT_EQ(resolveReplayCameraFov(0.f, kDefaultCameraFov), 0.f);
    EXPECT_FLOAT_EQ(resolveReplayCameraFov(std::nullopt, 78.f), 78.f);

    EXPECT_TRUE(shouldCaptureReplaySleepingView(true, false));
    EXPECT_FALSE(shouldCaptureReplaySleepingView(true, true));
    EXPECT_FALSE(shouldCaptureReplaySleepingView(false, false));
    EXPECT_FALSE(shouldCaptureReplaySleepingView(false, true));
}

TEST(HudAndOverlayPolicyTest, TargetViewOverridesPerspectiveAndRestoresUncontrolledBaseline) {
    using core::replay::resolveReplayViewPerspective;
    using core::replay::resolveTargetViewPerspective;
    EXPECT_EQ(resolveTargetViewPerspective(true, false, 1), 0);
    EXPECT_EQ(resolveTargetViewPerspective(true, false, 2), 0);
    EXPECT_EQ(resolveTargetViewPerspective(true, true, 0), 1);
    EXPECT_EQ(resolveTargetViewPerspective(false, true, 0), 1);
    EXPECT_EQ(resolveTargetViewPerspective(false, false, 2), 2);

    EXPECT_EQ(resolveReplayViewPerspective(false, false, false, false, 2), 2);
    EXPECT_EQ(resolveReplayViewPerspective(false, true, true, false, 0), 0);
    EXPECT_EQ(resolveReplayViewPerspective(false, true, false, true, 1), 1);

    EXPECT_EQ(resolveReplayViewPerspective(true, true, false, false, 0), 0);
    EXPECT_EQ(resolveReplayViewPerspective(true, true, false, true, 2), 0);
    EXPECT_EQ(resolveReplayViewPerspective(true, true, true, false, 0), 1);
    EXPECT_EQ(resolveReplayViewPerspective(true, true, true, false, 1), 1);
    EXPECT_EQ(resolveReplayViewPerspective(true, true, true, false, 2), 2);

    EXPECT_EQ(resolveReplayViewPerspective(true, false, false, false, 1), 0);
    EXPECT_EQ(resolveReplayViewPerspective(true, false, true, false, 2), 0);
    EXPECT_EQ(resolveReplayViewPerspective(true, false, false, true, 0), 0);
    EXPECT_EQ(resolveReplayViewPerspective(true, false, false, true, 1), 1);
    EXPECT_EQ(resolveReplayViewPerspective(true, false, true, true, 2), 2);
}

TEST(HudAndOverlayPolicyTest, BuildsRecordingHudSnapshotForRecordingPausedAndHiddenStates) {
    RecordingHudInputs recordingInputs{};
    recordingInputs.recordingActive  = true;
    recordingInputs.recordingPaused  = false;
    recordingInputs.indicatorPos     = RecordingIndicatorPosition::TopLeft;
    recordingInputs.recordedTicks    = 1300;
    recordingInputs.thumbnailPending = true;
    recordingInputs.pausedLabel      = "PAUSED";
    recordingInputs.recordingLabel   = "REC";
    recordingInputs.wholeHudHidden   = true;
    recordingInputs.chatHidden       = true;
    recordingInputs.bossBarHidden    = false;
    recordingInputs.titleHidden      = true;
    recordingInputs.scoreboardHidden    = false;
    recordingInputs.actionBarHidden     = true;
    recordingInputs.touchMovementHidden = true;

    auto const recordingSnapshot = buildRecordingHudSnapshot(recordingInputs);
    EXPECT_EQ(recordingSnapshot.recordState, RecordUiState::Recording);
    EXPECT_EQ(recordingSnapshot.indicatorPos, RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(recordingSnapshot.recordedTicks, 1300);
    EXPECT_TRUE(recordingSnapshot.thumbnailPending);
    EXPECT_EQ(recordingSnapshot.statusText, recordingStatusLabel(RecordUiState::Recording, "PAUSED", "REC"));
    EXPECT_EQ(recordingSnapshot.statusText, "REC");
    EXPECT_EQ(recordingSnapshot.timeText, "01:05");
    EXPECT_TRUE(recordingSnapshot.wholeHudHidden);
    EXPECT_TRUE(recordingSnapshot.chatHidden);
    EXPECT_FALSE(recordingSnapshot.bossBarHidden);
    EXPECT_TRUE(recordingSnapshot.titleHidden);
    EXPECT_FALSE(recordingSnapshot.scoreboardHidden);
    EXPECT_TRUE(recordingSnapshot.actionBarHidden);
    EXPECT_TRUE(recordingSnapshot.touchMovementHidden);

    RecordingHudInputs pausedInputs  = recordingInputs;
    pausedInputs.recordingPaused     = true;
    pausedInputs.indicatorPos        = RecordingIndicatorPosition::TopRight;
    pausedInputs.recordedTicks       = 73220;
    pausedInputs.thumbnailPending    = false;
    pausedInputs.wholeHudHidden      = false;
    pausedInputs.chatHidden          = false;
    pausedInputs.bossBarHidden       = true;
    pausedInputs.titleHidden         = false;
    pausedInputs.scoreboardHidden    = true;
    pausedInputs.actionBarHidden     = false;
    pausedInputs.touchMovementHidden = false;

    auto const pausedSnapshot = buildRecordingHudSnapshot(pausedInputs);
    EXPECT_EQ(pausedSnapshot.recordState, RecordUiState::Paused);
    EXPECT_EQ(pausedSnapshot.indicatorPos, RecordingIndicatorPosition::TopRight);
    EXPECT_EQ(pausedSnapshot.recordedTicks, 73220);
    EXPECT_FALSE(pausedSnapshot.thumbnailPending);
    EXPECT_EQ(pausedSnapshot.statusText, recordingStatusLabel(RecordUiState::Paused, "PAUSED", "REC"));
    EXPECT_EQ(pausedSnapshot.statusText, "PAUSED");
    EXPECT_EQ(pausedSnapshot.timeText, "1:01:01");
    EXPECT_FALSE(pausedSnapshot.wholeHudHidden);
    EXPECT_FALSE(pausedSnapshot.chatHidden);
    EXPECT_TRUE(pausedSnapshot.bossBarHidden);
    EXPECT_FALSE(pausedSnapshot.titleHidden);
    EXPECT_TRUE(pausedSnapshot.scoreboardHidden);
    EXPECT_FALSE(pausedSnapshot.actionBarHidden);
    EXPECT_FALSE(pausedSnapshot.touchMovementHidden);

    RecordingHudInputs hiddenInputs   = pausedInputs;
    hiddenInputs.replayOrExportActive = true;
    hiddenInputs.indicatorPos         = RecordingIndicatorPosition::Hidden;
    hiddenInputs.recordedTicks        = -40;

    auto const hiddenSnapshot = buildRecordingHudSnapshot(hiddenInputs);
    EXPECT_EQ(hiddenSnapshot.recordState, RecordUiState::Hidden);
    EXPECT_EQ(hiddenSnapshot.indicatorPos, RecordingIndicatorPosition::Hidden);
    EXPECT_EQ(hiddenSnapshot.statusText, "REC");
    EXPECT_EQ(hiddenSnapshot.timeText, "00:00");
}

TEST(HudAndOverlayPolicyTest, IndicatorVisibilityAndSignatureRespectPositionAndThumbnailPending) {
    EXPECT_TRUE(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopLeft,
        RecordingIndicatorPosition::TopLeft,
        false
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopLeft,
        RecordingIndicatorPosition::TopRight,
        false
    ));
    EXPECT_TRUE(isRecordingIndicatorVisibleAt(
        RecordUiState::Paused,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopRight,
        false
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Paused,
        RecordingIndicatorPosition::Hidden,
        RecordingIndicatorPosition::Hidden,
        false
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopLeft,
        RecordingIndicatorPosition::TopLeft,
        true
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Idle,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopRight,
        false
    ));
    EXPECT_FALSE(isRecordingIndicatorVisibleAt(
        RecordUiState::Hidden,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopRight,
        false
    ));

    EXPECT_EQ(computeRecordingHudSignature(RecordUiState::Hidden, RecordingIndicatorPosition::TopRight, 200, false), 0);
    EXPECT_EQ(computeRecordingHudSignature(RecordUiState::Idle, RecordingIndicatorPosition::TopLeft, 200, false), 0);
    EXPECT_EQ(
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::Hidden, 200, false),
        0
    );
    EXPECT_EQ(
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 200, true),
        0
    );

    int64_t const sigRecRight0s =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 0, false);
    int64_t const sigRecRightSameSec =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 19, false);
    int64_t const sigRecRight1s =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 20, false);
    int64_t const sigPausedRight0s =
        computeRecordingHudSignature(RecordUiState::Paused, RecordingIndicatorPosition::TopRight, 0, false);
    int64_t const sigRecLeft0s =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopLeft, 0, false);
    int64_t const sigPausedLeft1s =
        computeRecordingHudSignature(RecordUiState::Paused, RecordingIndicatorPosition::TopLeft, 20, false);

    EXPECT_NE(sigRecRight0s, 0);
    EXPECT_EQ(sigRecRight0s, sigRecRightSameSec);

    std::unordered_set<int64_t> const distinctSignatures{
        sigRecRight0s,
        sigRecRight1s,
        sigPausedRight0s,
        sigRecLeft0s,
        sigPausedLeft1s,
    };
    EXPECT_EQ(distinctSignatures.size(), 5u);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyControlsNativeTouchMovementAndInputCapture) {
    auto const check = [](OverlayFrameInputs inputs, bool hideMovement, bool consumeAll) {
        auto const decision = evaluateOverlayFramePolicy(inputs);
        EXPECT_EQ(decision.hideNativeTouchMovement, hideMovement);
        EXPECT_EQ(decision.consumeAllInput, consumeAll);
    };
    check({}, false, false);
    check({.editorVisible = true}, false, false); // Paused free camera.
    check({.exportActive = true}, true, true);
    check({.allowUi = false, .exportActive = true}, true, false);
    check({.browserVisible = true}, true, true);
    check({.recordDialogVisible = true}, true, true);
    check({.modalOpen = true}, false, true);
    check({.expandedSheetOpen = true, .previewCameraActive = true, .followActive = true}, false, false);
    check({.editorVisible = true, .modalOpen = true}, true, true);
    check({.editorVisible = true, .popupOpen = true}, true, true);
    check({.editorVisible = true, .expandedSheetOpen = true}, true, false);
    check({.editorVisible = true, .previewCameraActive = true}, true, false);
    check({.editorVisible = true, .followActive = true}, true, false);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyComputesWindowsSurfaceAndForcedExportFlags) {
    OverlayFrameInputs disallowedInputs{};
    disallowedInputs.allowUi             = false;
    disallowedInputs.browserVisible      = true;
    disallowedInputs.editorVisible       = true;
    disallowedInputs.exportActive        = true;
    disallowedInputs.forceExportOverlay  = true;
    disallowedInputs.recordDialogVisible = true;

    auto const disallowed = evaluateOverlayFramePolicy(disallowedInputs);
    EXPECT_FALSE(disallowed.browserOpen);
    EXPECT_FALSE(disallowed.editorOpen);
    EXPECT_FALSE(disallowed.exportOverlay);
    EXPECT_FALSE(disallowed.recordDialog);
    EXPECT_FALSE(disallowed.uiActive);
    EXPECT_TRUE(disallowed.cameraOverrideActive);
    EXPECT_FALSE(disallowed.nativeEditControl);
    EXPECT_FALSE(disallowed.suppressPreview);
    EXPECT_FALSE(disallowed.consumeAllInput);

    OverlayFrameInputs unforcedExportInputs{};
    unforcedExportInputs.allowUi            = true;
    unforcedExportInputs.exportActive       = true;
    unforcedExportInputs.forceExportOverlay = false;

    auto const unforcedExport = evaluateOverlayFramePolicy(unforcedExportInputs);
    EXPECT_FALSE(unforcedExport.browserOpen);
    EXPECT_FALSE(unforcedExport.editorOpen);
    EXPECT_TRUE(unforcedExport.exportOverlay);
    EXPECT_FALSE(unforcedExport.recordDialog);
    EXPECT_FALSE(unforcedExport.uiActive);
    EXPECT_TRUE(unforcedExport.cameraOverrideActive);
    EXPECT_FALSE(unforcedExport.nativeEditControl);
    EXPECT_TRUE(unforcedExport.consumeAllInput);

    OverlayFrameInputs forcedExportInputs = unforcedExportInputs;
    forcedExportInputs.forceExportOverlay = true;

    auto const forcedExport = evaluateOverlayFramePolicy(forcedExportInputs);
    EXPECT_TRUE(forcedExport.exportOverlay);
    EXPECT_TRUE(forcedExport.uiActive);
    EXPECT_TRUE(forcedExport.cameraOverrideActive);
    EXPECT_TRUE(forcedExport.consumeAllInput);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyComputesAndroidTransitionNativeEditAndConsumeAll) {
    OverlayFrameInputs transitioningInputs{};
    transitioningInputs.allowUi             = true;
    transitioningInputs.transitioning       = true;
    transitioningInputs.browserVisible      = true;
    transitioningInputs.editorVisible       = true;
    transitioningInputs.recordDialogVisible = true;
    transitioningInputs.exportActive        = true;
    transitioningInputs.forceExportOverlay  = false;

    auto const transitioning = evaluateOverlayFramePolicy(transitioningInputs);
    EXPECT_FALSE(transitioning.browserOpen);
    EXPECT_FALSE(transitioning.editorOpen);
    EXPECT_FALSE(transitioning.recordDialog);
    EXPECT_FALSE(transitioning.nativeEditControl);
    EXPECT_FALSE(transitioning.suppressPreview);
    EXPECT_TRUE(transitioning.exportOverlay);
    EXPECT_TRUE(transitioning.cameraOverrideActive);
    EXPECT_TRUE(transitioning.consumeAllInput);

    OverlayFrameInputs freeCamEditorInputs{};
    freeCamEditorInputs.allowUi                = true;
    freeCamEditorInputs.editorVisible          = true;
    freeCamEditorInputs.followThirdPersonOrbit = false;
    freeCamEditorInputs.autoPreviewEnabled     = false;

    auto const freeCamNoPreview = evaluateOverlayFramePolicy(freeCamEditorInputs);
    EXPECT_TRUE(freeCamNoPreview.editorOpen);
    EXPECT_TRUE(freeCamNoPreview.uiActive);
    EXPECT_TRUE(freeCamNoPreview.cameraOverrideActive);
    EXPECT_TRUE(freeCamNoPreview.nativeEditControl);
    EXPECT_TRUE(freeCamNoPreview.suppressPreview);
    EXPECT_FALSE(freeCamNoPreview.consumeAllInput);

    OverlayFrameInputs autoPreviewInputs = freeCamEditorInputs;
    autoPreviewInputs.autoPreviewEnabled = true;

    auto const freeCamWithPreview = evaluateOverlayFramePolicy(autoPreviewInputs);
    EXPECT_TRUE(freeCamWithPreview.nativeEditControl);
    EXPECT_FALSE(freeCamWithPreview.suppressPreview);
    EXPECT_FALSE(freeCamWithPreview.consumeAllInput);

    OverlayFrameInputs browserConsumeInputs{};
    browserConsumeInputs.browserVisible = true;
    EXPECT_TRUE(evaluateOverlayFramePolicy(browserConsumeInputs).consumeAllInput);

    OverlayFrameInputs recordDialogConsumeInputs{};
    recordDialogConsumeInputs.recordDialogVisible = true;
    EXPECT_TRUE(evaluateOverlayFramePolicy(recordDialogConsumeInputs).consumeAllInput);

    OverlayFrameInputs exportConsumeInputs{};
    exportConsumeInputs.exportActive = true;
    EXPECT_TRUE(evaluateOverlayFramePolicy(exportConsumeInputs).consumeAllInput);

    OverlayFrameInputs popupConsumeInputs = freeCamEditorInputs;
    popupConsumeInputs.popupOpen          = true;
    EXPECT_TRUE(evaluateOverlayFramePolicy(popupConsumeInputs).consumeAllInput);

    OverlayFrameInputs orbitConsumeInputs{};
    orbitConsumeInputs.followThirdPersonOrbit = true;
    EXPECT_TRUE(evaluateOverlayFramePolicy(orbitConsumeInputs).consumeAllInput);

    OverlayFrameInputs hideMovementConsumeInputs{};
    hideMovementConsumeInputs.hideNativeMovementControls = true;
    EXPECT_FALSE(evaluateOverlayFramePolicy(hideMovementConsumeInputs).consumeAllInput);

    OverlayFrameInputs hideMovementEditorInputs         = freeCamEditorInputs;
    hideMovementEditorInputs.hideNativeMovementControls = true;
    auto const hidden = evaluateOverlayFramePolicy(hideMovementEditorInputs);
    EXPECT_FALSE(hidden.consumeAllInput);
    EXPECT_TRUE(hidden.nativeEditControl);
    EXPECT_TRUE(hidden.suppressPreview);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyYieldsToNativeMenuUnlessExportOverlayForced) {
    OverlayFrameInputs pausedInputs{};
    pausedInputs.allowUi             = true;
    pausedInputs.browserVisible      = true;
    pausedInputs.editorVisible       = true;
    pausedInputs.recordDialogVisible = true;
    pausedInputs.popupOpen           = true;
    pausedInputs.modalOpen           = true;
    pausedInputs.followThirdPersonOrbit = true;
    pausedInputs.nativeMenuOpen      = true;

    auto const paused = evaluateOverlayFramePolicy(pausedInputs);
    EXPECT_TRUE(paused.nativeMenuYield);
    EXPECT_FALSE(paused.browserOpen);
    EXPECT_FALSE(paused.editorOpen);
    EXPECT_FALSE(paused.recordDialog);
    EXPECT_FALSE(paused.exportOverlay);
    EXPECT_FALSE(paused.uiActive);
    EXPECT_FALSE(paused.cameraOverrideActive);
    EXPECT_FALSE(paused.nativeEditControl);
    EXPECT_FALSE(paused.suppressPreview);
    EXPECT_FALSE(paused.consumeAllInput);
    EXPECT_FALSE(paused.hideNativeTouchMovement);

    OverlayFrameInputs unforcedExportPaused = pausedInputs;
    unforcedExportPaused.exportActive       = true;
    unforcedExportPaused.forceExportOverlay = false;
    auto const exportYielded = evaluateOverlayFramePolicy(unforcedExportPaused);
    EXPECT_TRUE(exportYielded.nativeMenuYield);
    EXPECT_FALSE(exportYielded.exportOverlay);
    EXPECT_FALSE(exportYielded.uiActive);
    EXPECT_FALSE(exportYielded.consumeAllInput);
    EXPECT_TRUE(exportYielded.cameraOverrideActive);

    OverlayFrameInputs forcedExportPaused = unforcedExportPaused;
    forcedExportPaused.forceExportOverlay = true;
    auto const exportKept = evaluateOverlayFramePolicy(forcedExportPaused);
    EXPECT_FALSE(exportKept.nativeMenuYield);
    EXPECT_TRUE(exportKept.exportOverlay);
    EXPECT_TRUE(exportKept.uiActive);
    EXPECT_TRUE(exportKept.consumeAllInput);
    EXPECT_TRUE(exportKept.cameraOverrideActive);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyYieldsWhenEditorUiHiddenUnlessForcedExportOrNativeMenu) {
    OverlayFrameInputs hiddenInputs{};
    hiddenInputs.allowUi                = true;
    hiddenInputs.browserVisible         = true;
    hiddenInputs.editorVisible          = true;
    hiddenInputs.recordDialogVisible    = true;
    hiddenInputs.popupOpen              = true;
    hiddenInputs.modalOpen              = true;
    hiddenInputs.followThirdPersonOrbit = true;
    hiddenInputs.editorUiHidden         = true;

    auto const hidden = evaluateOverlayFramePolicy(hiddenInputs);
    EXPECT_TRUE(hidden.editorUiHiddenYield);
    EXPECT_FALSE(hidden.nativeMenuYield);
    EXPECT_FALSE(hidden.browserOpen);
    EXPECT_FALSE(hidden.editorOpen);
    EXPECT_FALSE(hidden.recordDialog);
    EXPECT_FALSE(hidden.exportOverlay);
    EXPECT_FALSE(hidden.uiActive);
    EXPECT_FALSE(hidden.cameraOverrideActive);
    EXPECT_FALSE(hidden.nativeEditControl);
    EXPECT_FALSE(hidden.suppressPreview);
    EXPECT_FALSE(hidden.consumeAllInput);
    EXPECT_FALSE(hidden.hideNativeTouchMovement);

    OverlayFrameInputs unforcedExportHidden = hiddenInputs;
    unforcedExportHidden.exportActive       = true;
    unforcedExportHidden.forceExportOverlay = false;
    auto const exportVisible                = evaluateOverlayFramePolicy(unforcedExportHidden);
    EXPECT_TRUE(exportVisible.editorUiHiddenYield);
    EXPECT_FALSE(exportVisible.nativeMenuYield);
    EXPECT_FALSE(exportVisible.editorOpen);
    EXPECT_TRUE(exportVisible.exportOverlay);
    EXPECT_FALSE(exportVisible.uiActive);
    EXPECT_FALSE(exportVisible.consumeAllInput);
    EXPECT_TRUE(exportVisible.cameraOverrideActive);

    OverlayFrameInputs forcedExportHidden = unforcedExportHidden;
    forcedExportHidden.forceExportOverlay = true;
    auto const forced                     = evaluateOverlayFramePolicy(forcedExportHidden);
    EXPECT_FALSE(forced.editorUiHiddenYield);
    EXPECT_FALSE(forced.nativeMenuYield);
    EXPECT_TRUE(forced.editorOpen);
    EXPECT_TRUE(forced.exportOverlay);
    EXPECT_TRUE(forced.uiActive);
    EXPECT_TRUE(forced.consumeAllInput);
    EXPECT_TRUE(forced.cameraOverrideActive);

    OverlayFrameInputs nativeMenuHidden = hiddenInputs;
    nativeMenuHidden.nativeMenuOpen     = true;
    nativeMenuHidden.exportActive       = true;
    nativeMenuHidden.forceExportOverlay = false;
    auto const paused                   = evaluateOverlayFramePolicy(nativeMenuHidden);
    EXPECT_TRUE(paused.editorUiHiddenYield);
    EXPECT_TRUE(paused.nativeMenuYield);
    EXPECT_FALSE(paused.browserOpen);
    EXPECT_FALSE(paused.editorOpen);
    EXPECT_FALSE(paused.recordDialog);
    EXPECT_FALSE(paused.exportOverlay);
    EXPECT_FALSE(paused.uiActive);
    EXPECT_FALSE(paused.consumeAllInput);

    OverlayFrameInputs nativeMenuForced = nativeMenuHidden;
    nativeMenuForced.forceExportOverlay = true;
    auto const pausedForced             = evaluateOverlayFramePolicy(nativeMenuForced);
    EXPECT_FALSE(pausedForced.editorUiHiddenYield);
    EXPECT_FALSE(pausedForced.nativeMenuYield);
    EXPECT_TRUE(pausedForced.exportOverlay);
    EXPECT_TRUE(pausedForced.uiActive);
    EXPECT_TRUE(pausedForced.consumeAllInput);

    OverlayFrameInputs notHidden = hiddenInputs;
    notHidden.editorUiHidden     = false;
    auto const shown             = evaluateOverlayFramePolicy(notHidden);
    EXPECT_FALSE(shown.editorUiHiddenYield);
    EXPECT_FALSE(shown.nativeMenuYield);
    EXPECT_TRUE(shown.browserOpen);
    EXPECT_TRUE(shown.editorOpen);
    EXPECT_TRUE(shown.recordDialog);
    EXPECT_TRUE(shown.uiActive);
    EXPECT_TRUE(shown.consumeAllInput);
}

TEST(HudAndOverlayPolicyTest, OverlayPolicyYieldsWhenNonSpectatorModeUnlessForcedExportOrNativeMenu) {
    OverlayFrameInputs inputs{};
    inputs.allowUi                = true;
    inputs.browserVisible         = true;
    inputs.editorVisible          = true;
    inputs.recordDialogVisible    = true;
    inputs.popupOpen              = true;
    inputs.modalOpen              = true;
    inputs.followThirdPersonOrbit = true;
    inputs.nonSpectatorMode       = true;

    auto const yielded = evaluateOverlayFramePolicy(inputs);
    EXPECT_TRUE(yielded.nonSpectatorYield);
    EXPECT_FALSE(yielded.nativeMenuYield);
    EXPECT_FALSE(yielded.editorUiHiddenYield);
    EXPECT_FALSE(yielded.browserOpen);
    EXPECT_FALSE(yielded.editorOpen);
    EXPECT_FALSE(yielded.recordDialog);
    EXPECT_FALSE(yielded.exportOverlay);
    EXPECT_FALSE(yielded.uiActive);
    EXPECT_FALSE(yielded.cameraOverrideActive);
    EXPECT_FALSE(yielded.nativeEditControl);
    EXPECT_FALSE(yielded.suppressPreview);
    EXPECT_FALSE(yielded.consumeAllInput);
    EXPECT_FALSE(yielded.hideNativeTouchMovement);

    OverlayFrameInputs unforcedExport = inputs;
    unforcedExport.exportActive       = true;
    unforcedExport.forceExportOverlay = false;
    auto const exportVisible          = evaluateOverlayFramePolicy(unforcedExport);
    EXPECT_TRUE(exportVisible.nonSpectatorYield);
    EXPECT_FALSE(exportVisible.nativeMenuYield);
    EXPECT_FALSE(exportVisible.editorOpen);
    EXPECT_TRUE(exportVisible.exportOverlay);
    EXPECT_FALSE(exportVisible.uiActive);
    EXPECT_FALSE(exportVisible.consumeAllInput);
    EXPECT_TRUE(exportVisible.cameraOverrideActive);

    OverlayFrameInputs forcedExport = unforcedExport;
    forcedExport.forceExportOverlay = true;
    auto const forced               = evaluateOverlayFramePolicy(forcedExport);
    EXPECT_FALSE(forced.nonSpectatorYield);
    EXPECT_FALSE(forced.nativeMenuYield);
    EXPECT_TRUE(forced.editorOpen);
    EXPECT_TRUE(forced.exportOverlay);
    EXPECT_TRUE(forced.uiActive);
    EXPECT_TRUE(forced.consumeAllInput);
    EXPECT_TRUE(forced.cameraOverrideActive);

    OverlayFrameInputs nativeMenu = inputs;
    nativeMenu.nativeMenuOpen     = true;
    nativeMenu.exportActive       = true;
    nativeMenu.forceExportOverlay = false;
    auto const paused             = evaluateOverlayFramePolicy(nativeMenu);
    EXPECT_TRUE(paused.nonSpectatorYield);
    EXPECT_TRUE(paused.nativeMenuYield);
    EXPECT_FALSE(paused.browserOpen);
    EXPECT_FALSE(paused.editorOpen);
    EXPECT_FALSE(paused.recordDialog);
    EXPECT_FALSE(paused.exportOverlay);
    EXPECT_FALSE(paused.uiActive);
    EXPECT_FALSE(paused.consumeAllInput);

    OverlayFrameInputs spectator = inputs;
    spectator.nonSpectatorMode   = false;
    auto const shown             = evaluateOverlayFramePolicy(spectator);
    EXPECT_FALSE(shown.nonSpectatorYield);
    EXPECT_FALSE(shown.nativeMenuYield);
    EXPECT_TRUE(shown.browserOpen);
    EXPECT_TRUE(shown.editorOpen);
    EXPECT_TRUE(shown.recordDialog);
    EXPECT_TRUE(shown.uiActive);
    EXPECT_TRUE(shown.consumeAllInput);
}

TEST(HudAndOverlayPolicyTest, ReplayWorldPauseScreenWithBrowserVisibleDoesNotYieldNativeMenu) {
    // Call sites (EditorRuntimeHost, ImGuiRenderer, AndroidHudOverlay) derive nativeMenuOpen
    // as nonHudScreen && !browserVisible && !recordDialogVisible without exempting replay screen previews.
    auto const deriveNativeMenuOpen = [](bool nonHudScreen, bool browserVisible, bool recordDialogVisible) noexcept {
        return nonHudScreen && !browserVisible && !recordDialogVisible;
    };

    // pause_screen in a replay world with browserVisible == true must not trigger nativeMenuYield.
    OverlayFrameInputs withBrowser{};
    withBrowser.allowUi        = true;
    withBrowser.browserVisible = true;
    withBrowser.nativeMenuOpen = deriveNativeMenuOpen(true, withBrowser.browserVisible, false);
    auto const browserDecision = evaluateOverlayFramePolicy(withBrowser);
    EXPECT_FALSE(browserDecision.nativeMenuYield);
    EXPECT_TRUE(browserDecision.browserOpen);
    EXPECT_TRUE(browserDecision.uiActive);
    EXPECT_TRUE(browserDecision.consumeAllInput);

    // Same pause_screen with browserVisible == false yields to the native menu.
    OverlayFrameInputs withoutBrowser{};
    withoutBrowser.allowUi        = true;
    withoutBrowser.browserVisible = false;
    withoutBrowser.nativeMenuOpen = deriveNativeMenuOpen(true, withoutBrowser.browserVisible, false);
    auto const pausedDecision     = evaluateOverlayFramePolicy(withoutBrowser);
    EXPECT_TRUE(pausedDecision.nativeMenuYield);
    EXPECT_FALSE(pausedDecision.browserOpen);
    EXPECT_FALSE(pausedDecision.uiActive);

    // A poppable container screen (e.g. small_chest_screen) during screenPreview must still yield the editor UI.
    bool const screenPreview  = true;
    bool const poppableScreen = core::replay::isReplayPoppableScreen("small_chest_screen");
    EXPECT_TRUE(screenPreview);
    EXPECT_TRUE(poppableScreen);
    OverlayFrameInputs containerPreview{};
    containerPreview.allowUi        = true;
    containerPreview.editorVisible  = true;
    containerPreview.browserVisible = false;
    containerPreview.nativeMenuOpen = deriveNativeMenuOpen(true, containerPreview.browserVisible, false);
    auto const containerDecision    = evaluateOverlayFramePolicy(containerPreview);
    EXPECT_TRUE(containerDecision.nativeMenuYield);
    EXPECT_FALSE(containerDecision.editorOpen);
    EXPECT_FALSE(containerDecision.uiActive);
}

TEST(HudAndOverlayPolicyTest, EvaluateNativeMenuOpenHoldsThroughEmptyCloseTransition) {
    // Opening a chest screen sets nativeMenuOpen = true.
    bool const chestOpen = evaluateNativeMenuOpen({
        .inWorld             = true,
        .browserVisible      = false,
        .recordDialogVisible = false,
        .screenOpen          = true,
        .screenName          = "chest_screen",
        .scheduledPopCount   = 0,
        .prevNativeMenuOpen  = false,
    });
    EXPECT_TRUE(chestOpen);

    // Transient empty screen name right after a non-HUD screen holds true.
    bool const closingTransition = evaluateNativeMenuOpen({
        .inWorld             = true,
        .browserVisible      = false,
        .recordDialogVisible = false,
        .screenOpen          = false,
        .screenName          = "",
        .scheduledPopCount   = 0,
        .prevNativeMenuOpen  = chestOpen,
    });
    EXPECT_TRUE(closingTransition);

    // Returning to hud_screen with no scheduled pops clears to false.
    bool const backToHud = evaluateNativeMenuOpen({
        .inWorld             = true,
        .browserVisible      = false,
        .recordDialogVisible = false,
        .screenOpen          = false,
        .screenName          = "hud_screen",
        .scheduledPopCount   = 0,
        .prevNativeMenuOpen  = closingTransition,
    });
    EXPECT_FALSE(backToHud);

    // Empty screen name without prior native menu stays false.
    EXPECT_FALSE(evaluateNativeMenuOpen({
        .inWorld             = true,
        .screenOpen          = false,
        .screenName          = "",
        .scheduledPopCount   = 0,
        .prevNativeMenuOpen  = false,
    }));

    // Pending scheduled pops keep nativeMenuOpen true even on hud_screen or empty name.
    EXPECT_TRUE(evaluateNativeMenuOpen({
        .inWorld             = true,
        .screenOpen          = false,
        .screenName          = "hud_screen",
        .scheduledPopCount   = 1,
        .prevNativeMenuOpen  = false,
    }));
    EXPECT_TRUE(evaluateNativeMenuOpen({
        .inWorld             = true,
        .screenOpen          = false,
        .screenName          = "",
        .scheduledPopCount   = 2,
        .prevNativeMenuOpen  = false,
    }));

    // Out of world, browser visible, or record dialog visible always returns false.
    EXPECT_FALSE(evaluateNativeMenuOpen({
        .inWorld             = false,
        .screenOpen          = true,
        .screenName          = "chest_screen",
        .scheduledPopCount   = 1,
        .prevNativeMenuOpen  = true,
    }));
    EXPECT_FALSE(evaluateNativeMenuOpen({
        .inWorld             = true,
        .browserVisible      = true,
        .screenOpen          = true,
        .screenName          = "pause_screen",
        .scheduledPopCount   = 1,
        .prevNativeMenuOpen  = true,
    }));
    EXPECT_FALSE(evaluateNativeMenuOpen({
        .inWorld             = true,
        .recordDialogVisible = true,
        .screenOpen          = true,
        .screenName          = "pause_screen",
        .scheduledPopCount   = 1,
        .prevNativeMenuOpen  = true,
    }));
}

TEST(HudAndOverlayPolicyTest, ShouldQueryFrameSessionStateMatchesAnyActiveSurface) {
    OverlaySessionQueryInputs idle{};
    EXPECT_FALSE(shouldQueryFrameSessionState(idle));

    OverlaySessionQueryInputs editor{};
    editor.editorVisible = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(editor));

    OverlaySessionQueryInputs browser{};
    browser.browserVisible = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(browser));

    OverlaySessionQueryInputs dialog{};
    dialog.recordDialogVisible = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(dialog));

    OverlaySessionQueryInputs exporting{};
    exporting.exportActive = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(exporting));

    OverlaySessionQueryInputs forced{};
    forced.forceExportOverlay = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(forced));

    OverlaySessionQueryInputs capture{};
    capture.frameCaptureArmed = true;
    EXPECT_TRUE(shouldQueryFrameSessionState(capture));
}

TEST(HudAndOverlayPolicyTest, NormalizesAndClampsCustomUiScaleFactor) {
    EXPECT_FLOAT_EQ(clampUiScaleFactor(0.50f), kMinUiScaleFactor);
    EXPECT_FLOAT_EQ(clampUiScaleFactor(1.35f), 1.35f);
    EXPECT_FLOAT_EQ(clampUiScaleFactor(3.00f), kMaxUiScaleFactor);

    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(0.0f), 0.0f);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(-1.0f), 0.0f);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(std::numeric_limits<float>::infinity()), 0.0f);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(std::numeric_limits<float>::quiet_NaN()), 0.0f);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(0.50f), kMinUiScaleFactor);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(1.60f), 1.60f);
    EXPECT_FLOAT_EQ(normalizeCustomUiScaleFactor(3.00f), kMaxUiScaleFactor);
}

TEST(HudAndOverlayPolicyTest, AutoTierCapsAtLargeAndEffectiveScalePrefersCustomFactor) {
    namespace eui = playback::editor::ui;

    EXPECT_EQ(eui::resolveAutoTier(0.0f), UiScaleTier::Large);
    EXPECT_EQ(eui::resolveAutoTier(720.0f), UiScaleTier::Medium);
    EXPECT_EQ(eui::resolveAutoTier(899.0f), UiScaleTier::Medium);
    EXPECT_EQ(eui::resolveAutoTier(900.0f), UiScaleTier::Large);
    EXPECT_EQ(eui::resolveAutoTier(1080.0f), UiScaleTier::Large);
    EXPECT_EQ(eui::resolveAutoTier(1440.0f), UiScaleTier::Large);
    EXPECT_EQ(eui::resolveAutoTier(2160.0f), UiScaleTier::Large);

    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Auto, 0.0f, 720.0f), 1.25f);
    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Auto, 0.0f, 1080.0f), 1.50f);
    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Auto, 0.0f, 1440.0f), 1.50f);
    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Auto, 1.85f, 1080.0f), 1.85f);
    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Small, 3.00f, 1080.0f), kMaxUiScaleFactor);
    EXPECT_FLOAT_EQ(eui::calculateEffectiveReplayUIScale(UiScaleTier::Large, -1.0f, 1080.0f), 1.50f);
}

TEST(HudAndOverlayPolicyTest, StepUiScaleFactorStepsCoarselyAndClampsToRange) {
    namespace eui = playback::editor::ui;

    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(1.50f, 1, kUiScaleStepCoarse), 1.60f);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(1.50f, -1, kUiScaleStepCoarse), 1.40f);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(1.25f, 1, kUiScaleStepCoarse), 1.30f);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(1.25f, -1, kUiScaleStepCoarse), 1.20f);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(2.45f, 1, kUiScaleStepCoarse), kMaxUiScaleFactor);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(2.50f, 1, kUiScaleStepCoarse), kMaxUiScaleFactor);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(0.80f, -1, kUiScaleStepCoarse), kMinUiScaleFactor);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(0.75f, -1, kUiScaleStepCoarse), kMinUiScaleFactor);
    EXPECT_FLOAT_EQ(eui::stepUiScaleFactor(1.50f, 0, kUiScaleStepCoarse), 1.50f);
}

TEST(HudAndOverlayPolicyTest, ComputeSleepVignetteBoostClampsAndRampsLinearly) {
    using playback::core::replay::computeSleepVignetteBoost;

    EXPECT_FLOAT_EQ(computeSleepVignetteBoost(-10.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeSleepVignetteBoost(0.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeSleepVignetteBoost(30.0f), 0.35f);
    EXPECT_FLOAT_EQ(computeSleepVignetteBoost(60.0f), 0.7f);
    EXPECT_FLOAT_EQ(computeSleepVignetteBoost(120.0f), 0.7f);
}

} // namespace
} // namespace playback::core::ui
