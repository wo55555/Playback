#pragma once

#include "playback/state/editor/EditorViewModel.h"

#include <memory>

namespace playback::ports {
class IPreferencesStore;
class IRecordingSession;
class IReplaySession;
} // namespace playback::ports

namespace playback::state {
class EditorContext;
class EditorController;
namespace browser {
class ReplayBrowserViewModel;
} // namespace browser
namespace recording {
class RecordingViewModel;
} // namespace recording
} // namespace playback::state

namespace playback::app {

// Owns the shared 6-object editor runtime composition and enforces safe initialization and teardown order.
class EditorRuntimeHost {
public:
    EditorRuntimeHost();
    ~EditorRuntimeHost();

    EditorRuntimeHost(EditorRuntimeHost const&)            = delete;
    EditorRuntimeHost& operator=(EditorRuntimeHost const&) = delete;
    EditorRuntimeHost(EditorRuntimeHost&&)                 = delete;
    EditorRuntimeHost& operator=(EditorRuntimeHost&&)      = delete;

    void attach(
        ports::IReplaySession&                           replaySession,
        ports::IRecordingSession*                        recordingSession,
        state::editor::EditorViewModel::RuntimeCallbacks runtimeCallbacks,
        bool                                             initializeEditorVm = true,
        ports::IPreferencesStore*                        preferencesStore   = nullptr
    );
    void detach(bool resetState = false);
    void releaseForAbruptExit() noexcept;

    [[nodiscard]] state::EditorContext*                   context() noexcept;
    [[nodiscard]] state::EditorController*                controller() noexcept;
    [[nodiscard]] state::recording::RecordingViewModel*   recordingViewModel() noexcept;
    [[nodiscard]] state::browser::ReplayBrowserViewModel* browserViewModel() noexcept;
    [[nodiscard]] state::editor::EditorViewModel*         editorViewModel() noexcept;

private:
    std::unique_ptr<state::EditorContext>                   mContext;
    std::unique_ptr<state::EditorController>                mController;
    std::unique_ptr<state::recording::RecordingViewModel>   mRecordingVm;
    std::unique_ptr<state::browser::ReplayBrowserViewModel> mBrowserVm;
    std::unique_ptr<ports::IPreferencesStore>               mPreferencesStore;
    std::unique_ptr<state::editor::EditorViewModel>         mEditorVm;
};

} // namespace playback::app
