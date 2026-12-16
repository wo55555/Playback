#include "playback/app/PlaybackUiHost.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <utility>

namespace playback::app {

using namespace playback::i18n::literals;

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

void PlaybackUiHost::setCameraProviders(editor::ui::EditorRootView::CameraProviders providers) {
    mEditorRootView.setCameraProviders(std::move(providers));
}

state::editor::EditorViewModel::RuntimeCallbacks PlaybackUiHost::makeDefaultRuntimeCallbacks() {
    state::editor::EditorViewModel::RuntimeCallbacks callbacks{};
    callbacks.onUiScaleTierChanged      = [](core::ui::UiScaleTier tier) { editor::ui::setCurrentUiScaleTier(tier); };
    callbacks.onLayoutPreferenceChanged = [](core::ui::LayoutPreference pref) {
        editor::ui::setCurrentLayoutPreference(pref);
    };
    callbacks.onSimulatedInputModeChanged = [](std::optional<ports::InputMode> mode) {
        core::ui::globalInputModeTracker().setSimulatedInputMode(mode);
    };
    callbacks.onHudElementShownChanged = [](visuals::HudElement element, bool shown) {
        visuals::setHudElementShown(element, shown);
    };
    callbacks.queryHudElementShown = [](visuals::HudElement element) { return visuals::isHudElementShown(element); };
    callbacks.onPreviewAudioMutedChanged             = [](bool muted) { audio::preview::setMuted(muted); };
    callbacks.onPreviewAudioVolumeChanged            = [](float volume) { audio::preview::setVolume(volume); };
    callbacks.onPreviewAudioSilentWhilePausedChanged = [](bool silent) {
        audio::preview::setSilentWhilePaused(silent);
    };
    callbacks.queryPreviewAudio = []() {
        return state::editor::PreviewAudioUiState{
            .muted             = audio::preview::isMuted(),
            .volume            = audio::preview::volume(),
            .silentWhilePaused = audio::preview::isSilentWhilePaused(),
        };
    };
    callbacks.queryPreviewAudioMuted             = []() { return audio::preview::isMuted(); };
    callbacks.queryPreviewAudioVolume            = []() { return audio::preview::volume(); };
    callbacks.queryPreviewAudioSilentWhilePaused = []() { return audio::preview::isSilentWhilePaused(); };
    callbacks.onRecordingIndicatorChanged        = [](configuration::RecordingIndicatorPosition pos) {
        screen::setRecordingIndicatorPosition(pos);
    };
    callbacks.formatHistoryToast = [](state::EditorHistoryEvent const& event) -> std::string {
        if (event.kind == state::EditorHistoryEventKind::None) return {};
        auto const labelText = editor::ui::translateHistoryLabel(event.label);
        if (event.kind == state::EditorHistoryEventKind::Undo) {
            return event.steps > 1 ? "playback.refactorEditor.toast.undoSteps"_tr(event.steps, labelText)
                                   : "playback.refactorEditor.toast.undo"_tr(labelText);
        }
        if (event.kind == state::EditorHistoryEventKind::Redo) {
            return event.steps > 1 ? "playback.refactorEditor.toast.redoSteps"_tr(event.steps, labelText)
                                   : "playback.refactorEditor.toast.redo"_tr(labelText);
        }
        return {};
    };
    return callbacks;
}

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
