#include "Playback.h"

#include "playback/app/PlaybackApp.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/platform/PlatformFactory.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "ll/api/mod/RegisterHelper.h"

#include <memory>

namespace playback {

struct Playback::Impl {
    std::unique_ptr<app::PlaybackApp> mApp;
};

Playback::Playback() : impl(std::make_unique<Impl>()), mSelf(*ll::mod::NativeMod::current()) {
    impl->mApp = std::make_unique<app::PlaybackApp>(*this, platform::createPlatformBundle(*this));
}

Playback::~Playback() = default;

Playback& Playback::getInstance() {
    static Playback instance;
    return instance;
}

configuration::Config& Playback::getConfig() { return impl->mApp->config(); }

std::set<ll::event::ListenerPtr>& Playback::getEventListeners() { return impl->mApp->eventListeners(); }

void Playback::setupCommands() { impl->mApp->setupCommands(); }

bool Playback::hook() {
    if (!impl->mApp->hook()) return false;
    visuals::hookReplayEntityVisibility(true);
    return true;
}

bool Playback::unhook() {
    exporting::stopEncoderDetection();
    if (!impl->mApp->unhook()) return false;
    visuals::hookReplayEntityVisibility(false);
    return true;
}

bool Playback::refreshMode() { return impl->mApp->refreshMode(); }

void Playback::refreshMode(Level& level) { impl->mApp->refreshMode(level); }

PlaybackMode Playback::getMode() const { return impl->mApp->mode(); }

bool Playback::isReplayMode() const { return impl->mApp->isReplayMode(); }

bool Playback::load() { return impl->mApp->load(); }

bool Playback::enable() {
    if (!impl->mApp->enable()) return false;
    visuals::hookReplayEntityVisibility(true);
    return true;
}

bool Playback::disable() {
    exporting::stopEncoderDetection();
    if (!impl->mApp->disable()) return false;
    visuals::hookReplayEntityVisibility(false);
    return true;
}

} // namespace playback

LL_REGISTER_MOD(playback::Playback, playback::Playback::getInstance());
