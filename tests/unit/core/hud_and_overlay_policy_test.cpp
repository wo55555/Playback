#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/core/ui/RecordingHudModel.h"

#include <cstdint>
#include <unordered_set>

#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

TEST(HudAndOverlayPolicyTest, TargetViewOverridesPerspectiveAndRestoresUncontrolledBaseline) {
    using core::replay::resolveTargetViewPerspective;
    EXPECT_EQ(resolveTargetViewPerspective(true, false, 1), 0);
    EXPECT_EQ(resolveTargetViewPerspective(true, false, 2), 0);
    EXPECT_EQ(resolveTargetViewPerspective(true, true, 0), 1);
    EXPECT_EQ(resolveTargetViewPerspective(false, true, 0), 1);
    EXPECT_EQ(resolveTargetViewPerspective(false, false, 2), 2);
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

} // namespace
} // namespace playback::core::ui
