#pragma once

#include "playback/editor/ui/EditorRootView.h"
#include "playback/screen/RecordDialogs.h"
#include "playback/screen/select_replay/SelectReplayScreen.h"
#include "playback/state/EditorState.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/state/recording/RecordingViewModel.h"

#include "imgui.h"

#include <cstdint>

namespace playback::app {

enum class ActiveUiSurface : std::uint8_t { None, Browser, Editor };

class PlaybackUiHost {
public:
    struct Bindings {
        state::browser::ReplayBrowserViewModel* browser{nullptr};
        state::recording::RecordingViewModel*   recording{nullptr};
        state::editor::EditorViewModel*         editor{nullptr};
    };

    PlaybackUiHost()                                 = default;
    PlaybackUiHost(PlaybackUiHost const&)            = delete;
    PlaybackUiHost& operator=(PlaybackUiHost const&) = delete;

    void bind(Bindings bindings);
    void reset();
    void setGameTexture(ImTextureID texture);
    void setCameraProviders(editor::ui::EditorRootView::CameraProviders providers);

    [[nodiscard]] static state::editor::EditorViewModel::RuntimeCallbacks makeDefaultRuntimeCallbacks();

    [[nodiscard]] bool             isRecordingDialogVisible() const noexcept;
    [[nodiscard]] bool             thirdPersonOrbitModeActive() const noexcept;
    [[nodiscard]] bool             autoPreviewEnabled() const noexcept;
    [[nodiscard]] editor::ui::Rect viewportVideoRect() const;
    [[nodiscard]] editor::ui::Rect viewportOverlayRect() const;

    [[nodiscard]] core::ui::RectF nativeTopExclusionRect() const noexcept;
    [[nodiscard]] bool            hideNativeMovementControls() const noexcept;
    [[nodiscard]] bool            isTickInputOpen() const noexcept;
    [[nodiscard]] bool            isEditorModalOpen() const noexcept;
    void                          setSoftKeyboardHeightPx(float heightPx) noexcept;

    // Syncs EditorViewModel domain state (when bound), draws Browser or Editor surface according to
    // allowBrowser/allowEditor, and draws recording dialogs when enabled.
    ActiveUiSurface drawFrame(
        state::EditorState const& state,
        float                     dtSeconds,
        bool                      allowBrowser,
        bool                      allowEditor,
        bool                      drawRecordingDialogs = true
    );

private:
    Bindings                                  mBindings{};
    screen::select_replay::SelectReplayScreen mBrowserScreen;
    editor::ui::EditorRootView                mEditorRootView;
};

} // namespace playback::app
