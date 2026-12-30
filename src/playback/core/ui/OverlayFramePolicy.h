#pragma once

#include <cstdint>
#include <string_view>

namespace playback::core::ui {

struct NativeMenuOpenInputs {
    bool             inWorld{false};
    bool             browserVisible{false};
    bool             recordDialogVisible{false};
    bool             screenOpen{false};
    std::string_view screenName{};
    std::int32_t     scheduledPopCount{-1};
    bool             prevNativeMenuOpen{false};
};

[[nodiscard]] constexpr bool evaluateNativeMenuOpen(NativeMenuOpenInputs const& in) noexcept {
    if (!in.inWorld || in.browserVisible || in.recordDialogVisible) {
        return false;
    }
    if (in.screenOpen || in.scheduledPopCount > 0) {
        return true;
    }
    if (!in.screenName.empty()) {
        return in.screenName != "hud_screen";
    }
    return in.prevNativeMenuOpen;
}

struct OverlayFrameInputs {
    bool allowUi{true};
    bool transitioning{false};
    bool browserVisible{false};
    bool editorVisible{false};
    bool exportActive{false};
    bool forceExportOverlay{false};
    bool recordDialogVisible{false};
    bool popupOpen{false};
    bool followThirdPersonOrbit{false};
    bool autoPreviewEnabled{false};
    bool hideNativeMovementControls{false};
    bool modalOpen{false};
    bool expandedSheetOpen{false};
    bool previewCameraActive{false};
    bool followActive{false};
    bool nativeMenuOpen{false};
    bool editorUiHidden{false};
    bool nonSpectatorMode{false};
};

struct OverlayFrameDecision {
    bool browserOpen{false};
    bool editorOpen{false};
    bool exportOverlay{false};
    bool recordDialog{false};
    bool uiActive{false};
    bool cameraOverrideActive{false};
    bool nativeEditControl{false};
    bool suppressPreview{false};
    bool consumeAllInput{false};
    bool hideNativeTouchMovement{false};
    bool nativeMenuYield{false};
    bool editorUiHiddenYield{false};
    bool nonSpectatorYield{false};
};

[[nodiscard]] constexpr OverlayFrameDecision evaluateOverlayFramePolicy(OverlayFrameInputs const& in) noexcept {
    bool const           nativeMenuYield     = in.nativeMenuOpen && !in.forceExportOverlay;
    bool const           editorUiHiddenYield = in.editorUiHidden && !in.forceExportOverlay;
    bool const           nonSpectatorYield   = in.nonSpectatorMode && !in.forceExportOverlay;
    bool const           yieldOverlay        = nativeMenuYield || editorUiHiddenYield || nonSpectatorYield;
    bool const           surfacesAllowed     = in.allowUi && !in.transitioning && !yieldOverlay;
    OverlayFrameDecision d{};
    d.nativeMenuYield     = nativeMenuYield;
    d.editorUiHiddenYield = editorUiHiddenYield;
    d.nonSpectatorYield   = nonSpectatorYield;
    d.browserOpen         = surfacesAllowed && in.browserVisible;
    d.editorOpen          = surfacesAllowed && in.editorVisible;
    d.exportOverlay       = in.allowUi && in.exportActive && !nativeMenuYield;
    d.recordDialog        = surfacesAllowed && in.recordDialogVisible;
    d.uiActive = d.browserOpen || d.editorOpen || d.recordDialog || (in.forceExportOverlay && d.exportOverlay);
    d.cameraOverrideActive = d.editorOpen || in.exportActive;
    d.nativeEditControl    = d.editorOpen && !in.exportActive && !d.browserOpen && !d.recordDialog;
    d.suppressPreview      = d.nativeEditControl && !in.autoPreviewEnabled;
    d.consumeAllInput =
        d.browserOpen || d.recordDialog || (!editorUiHiddenYield && !nonSpectatorYield && d.exportOverlay)
        || (!yieldOverlay && (in.popupOpen || in.modalOpen || in.followThirdPersonOrbit));
    d.hideNativeTouchMovement = in.exportActive || d.browserOpen || d.recordDialog
        || (d.editorOpen && (in.modalOpen || in.popupOpen || in.expandedSheetOpen || in.previewCameraActive || in.followActive));
    return d;
}

struct OverlaySessionQueryInputs {
    bool editorVisible{false};
    bool browserVisible{false};
    bool recordDialogVisible{false};
    bool exportActive{false};
    bool forceExportOverlay{false};
    bool frameCaptureArmed{false};
};

[[nodiscard]] constexpr bool shouldQueryFrameSessionState(OverlaySessionQueryInputs const& in) noexcept {
    return in.editorVisible || in.browserVisible || in.recordDialogVisible || in.exportActive
        || in.forceExportOverlay || in.frameCaptureArmed;
}

} // namespace playback::core::ui
