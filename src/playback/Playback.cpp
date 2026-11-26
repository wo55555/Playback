#include "Playback.h"

#include "playback/app/PlaybackApp.h"
#include "playback/platform/windows/WindowsPlatformHost.h"

#include "ll/api/mod/RegisterHelper.h"

#include <memory>

namespace playback {

struct Playback::Impl {
    std::unique_ptr<app::PlaybackApp> mApp;
};

Playback::Playback() : impl(std::make_unique<Impl>()), mSelf(*ll::mod::NativeMod::current()) {
    impl->mApp = std::make_unique<app::PlaybackApp>(
        *this,
        std::make_unique<platform::windows::WindowsPlatformHost>(*this)
    );
}

Playback::~Playback() = default;

Playback& Playback::getInstance() {
    static Playback instance;
    return instance;
}

configuration::Config& Playback::getConfig() { return impl->mApp->config(); }

std::set<ll::event::ListenerPtr>& Playback::getEventListeners() { return impl->mApp->eventListeners(); }

void Playback::setupCommands() { impl->mApp->setupCommands(); }

void Playback::registerActions() { impl->mApp->registerActions(); }

bool Playback::hook() { return impl->mApp->hook(); }

bool Playback::unhook() { return impl->mApp->unhook(); }

bool Playback::refreshMode() { return impl->mApp->refreshMode(); }

void Playback::refreshMode(Level& level) { impl->mApp->refreshMode(level); }

PlaybackMode Playback::getMode() const { return impl->mApp->mode(); }

bool Playback::isReplayMode() const { return impl->mApp->isReplayMode(); }

bool Playback::load() { return impl->mApp->load(); }

bool Playback::enable() { return impl->mApp->enable(); }

bool Playback::disable() { return impl->mApp->disable(); }

} // namespace playback

LL_REGISTER_MOD(playback::Playback, playback::Playback::getInstance());
