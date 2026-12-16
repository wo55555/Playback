#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"

#include <atomic>

namespace playback::replay {

namespace {

std::atomic<ports::IReplaySession*>    gActiveReplaySession{nullptr};
std::atomic<IWindowsReplayHookBridge*> gActiveReplayHookBridge{nullptr};

} // namespace

void setActiveReplaySession(ports::IReplaySession* session) noexcept {
    gActiveReplaySession.store(session, std::memory_order_release);
}

ports::IReplaySession* tryActiveReplaySession() noexcept {
    return gActiveReplaySession.load(std::memory_order_acquire);
}

void setActiveReplayHookBridge(IWindowsReplayHookBridge* bridge) noexcept {
    gActiveReplayHookBridge.store(bridge, std::memory_order_release);
}

IWindowsReplayHookBridge* tryActiveReplayHookBridge() noexcept {
    return gActiveReplayHookBridge.load(std::memory_order_acquire);
}

bool isReplayLevel(Level const& level) {
    auto* bridge = tryActiveReplayHookBridge();
    return bridge ? bridge->matchesReplayLevel(level) : false;
}

} // namespace playback::replay
