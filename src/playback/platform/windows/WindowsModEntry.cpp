#include "playback/platform/windows/Playback.h"

#include "playback/exporting/EncoderDetection.h"
#include "playback/platform/PlatformFactory.h"
#include "playback/platform/windows/app/WindowsPlaybackApp.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "ll/api/mod/RegisterHelper.h"

#include <memory>

namespace playback {
namespace {

bool removeEntityVisibility() {
    if (visuals::tryHookReplayEntityVisibility(false)) return true;
    ports::logError("Unable to remove replay entity visibility hooks; refusing to unload Playback");
    return false;
}

} // namespace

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
    if (visuals::tryHookReplayEntityVisibility(true)) return true;
    ports::logError("Unable to install replay entity visibility hooks; rolling back runtime hooks");
    if (!unhook()) ports::logError("Playback hook rollback is incomplete");
    return false;
}

bool Playback::unhook() {
    exporting::stopEncoderDetection();
    bool const visibilityRemoved = removeEntityVisibility();
    bool const runtimeRemoved    = mApp->unhook();
    return visibilityRemoved && runtimeRemoved;
}

bool Playback::refreshMode() { return mApp->refreshMode(); }

void Playback::refreshMode(Level& level) { mApp->refreshMode(level); }

PlaybackMode Playback::getMode() const { return mApp->mode(); }

bool Playback::isReplayMode() const { return mApp->isReplayMode(); }

bool Playback::load() { return mApp->load(); }

bool Playback::enable() {
    if (!mApp->enable()) return false;
    if (visuals::tryHookReplayEntityVisibility(true)) return true;
    ports::logError("Unable to install replay entity visibility hooks; rolling back Playback enable");
    if (!disable()) ports::logError("Playback enable rollback is incomplete");
    return false;
}

bool Playback::disable() {
    exporting::stopEncoderDetection();
    bool const visibilityRemoved = removeEntityVisibility();
    bool const runtimeDisabled   = mApp->disable();
    return visibilityRemoved && runtimeDisabled;
}

} // namespace playback

LL_REGISTER_MOD(playback::Playback, playback::Playback::getInstance());
