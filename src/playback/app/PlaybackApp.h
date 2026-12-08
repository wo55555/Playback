#pragma once

#include "playback/Playback.h"
#include "playback/configuration/Config.h"
#include "playback/platform/PlatformFactory.h"

#include "ll/api/event/ListenerBase.h"

#include <atomic>
#include <memory>
#include <set>
#include <string>

class Level;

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
namespace editor {
class EditorViewModel;
} // namespace editor
namespace recording {
class RecordingViewModel;
} // namespace recording
} // namespace playback::state

namespace playback::app {

// Explicit lifecycle root owned by Playback, centralizing runtime ownership and teardown order.
class PlaybackApp {
public:
    PlaybackApp(Playback& owner, platform::PlatformBundle platformBundle);
    ~PlaybackApp();

    PlaybackApp(PlaybackApp const&)            = delete;
    PlaybackApp& operator=(PlaybackApp const&) = delete;
    PlaybackApp(PlaybackApp&&)                 = delete;
    PlaybackApp& operator=(PlaybackApp&&)      = delete;

    [[nodiscard]] configuration::Config&            config();
    [[nodiscard]] std::set<ll::event::ListenerPtr>& eventListeners();

    void setupCommands();

    [[nodiscard]] bool hook();
    [[nodiscard]] bool unhook();

    bool refreshMode();
    void refreshMode(Level& level);

    [[nodiscard]] PlaybackMode mode() const;
    [[nodiscard]] bool         isReplayMode() const;

    bool load();
    bool enable();
    bool disable();

    void attachEditorRuntime();
    void detachEditorRuntime();
    void logStartupDiagnostics();

private:
    Playback&                                mOwner;
    configuration::Config                    mConfig;
    platform::PlatformBundle                 mPlatformBundle;
    std::unique_ptr<state::EditorContext>                   mEditorContext;
    std::unique_ptr<ports::IReplaySession>                  mReplaySessionAdapter;
    std::unique_ptr<state::EditorController>                mEditorController;
    std::unique_ptr<ports::IRecordingSession>               mRecordingSession;
    std::unique_ptr<state::recording::RecordingViewModel>   mRecordingViewModel;
    std::unique_ptr<ports::IPreferencesStore>               mPreferencesStore;
    std::unique_ptr<state::editor::EditorViewModel>         mEditorViewModel;
    std::unique_ptr<state::browser::ReplayBrowserViewModel> mBrowserViewModel;
    std::set<ll::event::ListenerPtr>         mEventListeners;
    std::atomic<PlaybackMode>                mMode{PlaybackMode::Unknown};
    std::string                              mLevelId;
    bool                                     mCameraRenderInstalled{};
    bool                                     mGuiScaleInstalled{};
    bool                                     mRuntimeInstalled{};
    bool                                     mActiveRuntime{};
    bool                                     mShutDown{};
    bool                                     mDiagnosticsLogged{};
};

} // namespace playback::app
