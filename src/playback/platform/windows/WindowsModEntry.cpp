#include "playback/platform/windows/Playback.h"

#include "playback/exporting/EncoderDetection.h"
#include "playback/platform/PlatformFactory.h"
#include "playback/platform/windows/app/WindowsPlaybackApp.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "ll/api/mod/RegisterHelper.h"

#include <memory>

namespace playback {

Playback::Playback()
: mSelf(*ll::mod::NativeMod::current()),
  mApp(std::make_unique<platform::windows::app::WindowsPlaybackApp>(*this, platform::createPlatformBundle(*this))) {}

Playback::~Playback() = default;

Playback& Playback::getInstance() {
    static Playback instance;
    return instance;
}

configuration::Config& Playback::getConfig() { return mApp->config(); }

std::set<ll::event::ListenerPtr>& Playback::getEventListeners() { return mApp->eventListeners(); }

void Playback::setupCommands() { mApp->setupCommands(); }

bool Playback::hook() {
    if (!mApp->hook()) return false;
    visuals::hookReplayEntityVisibility(true);
    return true;
}

bool Playback::unhook() {
    exporting::stopEncoderDetection();
    if (!mApp->unhook()) return false;
    visuals::hookReplayEntityVisibility(false);
    return true;
}

bool Playback::refreshMode() { return mApp->refreshMode(); }

void Playback::refreshMode(Level& level) { mApp->refreshMode(level); }

PlaybackMode Playback::getMode() const { return mApp->mode(); }

bool Playback::isReplayMode() const { return mApp->isReplayMode(); }

bool Playback::load() { return mApp->load(); }

bool Playback::enable() {
    if (!mApp->enable()) return false;
    visuals::hookReplayEntityVisibility(true);
    return true;
}

bool Playback::disable() {
    exporting::stopEncoderDetection();
    if (!mApp->disable()) return false;
    visuals::hookReplayEntityVisibility(false);
    return true;
}

} // namespace playback

LL_REGISTER_MOD(playback::Playback, playback::Playback::getInstance());
