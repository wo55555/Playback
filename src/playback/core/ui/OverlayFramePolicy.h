#pragma once

namespace playback::core::ui {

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
};

[[nodiscard]] constexpr OverlayFrameDecision evaluateOverlayFramePolicy(OverlayFrameInputs const& in) noexcept {
    bool const           surfacesAllowed = in.allowUi && !in.transitioning;
    OverlayFrameDecision d{};
    d.browserOpen   = surfacesAllowed && in.browserVisible;
    d.editorOpen    = surfacesAllowed && in.editorVisible;
    d.exportOverlay = in.allowUi && in.exportActive;
    d.recordDialog  = surfacesAllowed && in.recordDialogVisible;
    d.uiActive      = d.browserOpen || d.editorOpen || d.recordDialog || (in.forceExportOverlay && d.exportOverlay);
    d.cameraOverrideActive = d.editorOpen || in.exportActive;
    d.nativeEditControl    = d.editorOpen && !in.exportActive && !d.browserOpen && !d.recordDialog;
    d.suppressPreview      = d.nativeEditControl && !in.autoPreviewEnabled;
    d.consumeAllInput      = d.browserOpen || d.recordDialog || in.exportActive || in.popupOpen
                     || in.hideNativeMovementControls
                     || (d.editorOpen && !in.exportActive && in.followThirdPersonOrbit);
    return d;
}

} // namespace playback::core::ui
