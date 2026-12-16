#pragma once

#include "playback/configuration/Config.h"

#include "ll/api/event/ListenerBase.h"
#include "ll/api/mod/NativeMod.h"

#include <memory>
#include <set>

class Level;

namespace playback {

namespace platform::windows::app {
class WindowsPlaybackApp;
} // namespace platform::windows::app

enum class PlaybackMode { Unknown, Record, Replay };

class Playback {
public:
    Playback();
    ~Playback();

    static Playback& getInstance();

    [[nodiscard]] configuration::Config& getConfig();

    [[nodiscard]] std::set<ll::event::ListenerPtr>& getEventListeners();

    void setupCommands();

    [[nodiscard]] bool hook();

    [[nodiscard]] bool unhook();

    bool refreshMode();

    void refreshMode(Level& level);

    [[nodiscard]] PlaybackMode getMode() const;

    [[nodiscard]] bool isReplayMode() const;

public:
    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();

    bool enable();

    bool disable();

private:
    ll::mod::NativeMod&                                         mSelf;
    std::unique_ptr<platform::windows::app::WindowsPlaybackApp> mApp;
};


} // namespace playback
