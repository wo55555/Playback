#pragma once

#include "playback/app/EditorRuntimeHost.h"
#include "playback/app/Playback.h"
#include "playback/configuration/Config.h"
#include "playback/platform/PlatformFactory.h"
#include "playback/platform/windows/Playback.h"

#include "ll/api/event/ListenerBase.h"

#include <atomic>
#include <memory>
#include <set>
#include <string>

class Level;

namespace playback::ports {
class IReplaySession;
} // namespace playback::ports

namespace playback::platform::windows::app {

// Explicit lifecycle root owned by Playback, centralizing runtime ownership and teardown order.
class WindowsPlaybackApp {
public:
    WindowsPlaybackApp(Playback& owner, platform::PlatformBundle platformBundle);
    ~WindowsPlaybackApp();

    WindowsPlaybackApp(WindowsPlaybackApp const&)            = delete;
    WindowsPlaybackApp& operator=(WindowsPlaybackApp const&) = delete;
    WindowsPlaybackApp(WindowsPlaybackApp&&)                 = delete;
    WindowsPlaybackApp& operator=(WindowsPlaybackApp&&)      = delete;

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
    [[nodiscard]] bool startUnifiedHost();

    Playback&                              mOwner;
    configuration::Config                  mConfig;
    platform::PlatformBundle               mPlatformBundle;
    std::unique_ptr<ports::IReplaySession> mReplaySessionAdapter;
    playback::app::EditorRuntimeHost       mEditorRuntime;
    ::playback::app::Playback              mUnifiedHost;
    std::set<ll::event::ListenerPtr>       mEventListeners;
    std::atomic<PlaybackMode>              mMode{PlaybackMode::Unknown};
    std::string                            mLevelId;
    bool                                   mCameraRenderInstalled{};
    bool                                   mGuiScaleInstalled{};
    bool                                   mRuntimeInstalled{};
    bool                                   mActiveRuntime{};
    bool                                   mShutDown{};
    bool                                   mDiagnosticsLogged{};
};

} // namespace playback::platform::windows::app
