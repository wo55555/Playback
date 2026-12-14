#include "playback/app/PlaybackUiHost.h"

namespace playback::app {

void PlaybackUiHost::bind(Bindings bindings) {
    mBindings = bindings;
    if (mBindings.editor != nullptr) {
        mEditorRootView.initializeInput();
    } else {
        mEditorRootView.resetVisualState();
    }
}

void PlaybackUiHost::reset() { mEditorRootView.resetVisualState(); }

void PlaybackUiHost::setGameTexture(ImTextureID texture) { mEditorRootView.setGameTexture(texture); }

bool PlaybackUiHost::isRecordingDialogVisible() const noexcept {
    return mBindings.recording != nullptr && mBindings.recording->isDialogVisible();
}

bool PlaybackUiHost::thirdPersonOrbitModeActive() const noexcept {
    return mBindings.editor != nullptr && mBindings.editor->uiState().thirdPersonOrbitModeActive;
}

bool PlaybackUiHost::autoPreviewEnabled() const noexcept {
    return mBindings.editor == nullptr || mBindings.editor->uiState().autoPreviewEnabled;
}

editor::ui::Rect PlaybackUiHost::viewportVideoRect() const {
    return mBindings.editor != nullptr ? mEditorRootView.viewportVideoRect(mBindings.editor->uiState())
                                       : editor::ui::Rect{};
}

editor::ui::Rect PlaybackUiHost::viewportOverlayRect() const { return mEditorRootView.viewportOverlayRect(); }

core::ui::RectF PlaybackUiHost::nativeTopExclusionRect() const noexcept {
    return mBindings.editor != nullptr ? mEditorRootView.layoutSolution().nativeTopExclusionRect : core::ui::RectF{};
}

bool PlaybackUiHost::hideNativeMovementControls() const noexcept {
    return mBindings.editor != nullptr && mEditorRootView.layoutSolution().hideNativeMovementControls;
}

bool PlaybackUiHost::isTickInputOpen() const noexcept {
    return mBindings.editor != nullptr && mBindings.editor->uiState().tickInput.open;
}

bool PlaybackUiHost::isEditorModalOpen() const noexcept {
    return mBindings.editor != nullptr && mBindings.editor->uiState().activeModal != state::editor::EditorModal::None;
}

void PlaybackUiHost::setSoftKeyboardHeightPx(float heightPx) noexcept {
    mEditorRootView.setSoftKeyboardHeightPx(heightPx);
}

ActiveUiSurface PlaybackUiHost::drawFrame(
    state::EditorState const& state,
    float                     dtSeconds,
    bool                      allowBrowser,
    bool                      allowEditor,
    bool                      drawRecordingDialogs
) {
    auto active = ActiveUiSurface::None;
    if (allowBrowser && state.browser.visible) {
        if (mBindings.browser != nullptr) {
            mBindings.browser->syncDomainState(state.browser);
            mBrowserScreen.draw(*mBindings.browser);
        }
        active = ActiveUiSurface::Browser;
    } else if (allowEditor) {
        if (mBindings.editor != nullptr) {
            mBindings.editor->syncDomainState(state, dtSeconds);
            mEditorRootView.draw(*mBindings.editor);
        }
        active = ActiveUiSurface::Editor;
    }

    if (drawRecordingDialogs && mBindings.recording != nullptr) {
        screen::drawRecordingDialogs(*mBindings.recording);
    }

    return active;
}

} // namespace playback::app
