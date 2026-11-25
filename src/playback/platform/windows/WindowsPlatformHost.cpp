#include "playback/platform/windows/WindowsPlatformHost.h"

#include "playback/Playback.h"

#include <Windows.h>

#include <atomic>

namespace playback::platform::windows {

WindowsPlatformHost::WindowsPlatformHost(Playback& owner) noexcept : mOwner(owner) {}

std::filesystem::path WindowsPlatformHost::modDir() const { return mOwner.getSelf().getModDir(); }

std::filesystem::path WindowsPlatformHost::dataDir() const { return mOwner.getSelf().getDataDir(); }

std::filesystem::path WindowsPlatformHost::configDir() const { return mOwner.getSelf().getConfigDir(); }

configuration::Config& WindowsPlatformHost::config() { return mOwner.getConfig(); }

void WindowsPlatformHost::log(ports::LogLevel level, std::string_view message) const {
    auto& logger = mOwner.getSelf().getLogger();
    switch (level) {
    case ports::LogLevel::Trace:
        logger.trace("{}", message);
        break;
    case ports::LogLevel::Debug:
        logger.debug("{}", message);
        break;
    case ports::LogLevel::Info:
        logger.info("{}", message);
        break;
    case ports::LogLevel::Warn:
        logger.warn("{}", message);
        break;
    case ports::LogLevel::Error:
        logger.error("{}", message);
        break;
    case ports::LogLevel::Fatal:
        logger.fatal("{}", message);
        break;
    }
}

ports::PlatformTraits WindowsPlatformHost::traits() const noexcept {
    return ports::PlatformTraits{
        .defaultInputMode        = ports::InputMode::MouseKeyboard,
        .hasDesktopWindow        = true,
        .supportsExternalProcess = true,
        .caseSensitiveFs         = false,
    };
}

bool WindowsPlatformHost::patchVtableSlot(void** slot, void* newFn, void** oldFnOut) {
    if (!slot || !newFn) return false;
    DWORD oldProtect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return false;
    }
    void* previous = std::atomic_ref<void*>(*slot).exchange(newFn, std::memory_order_acq_rel);
    if (oldFnOut) {
        *oldFnOut = previous;
    }
    DWORD ignoredProtect = 0;
    (void)VirtualProtect(slot, sizeof(void*), oldProtect, &ignoredProtect);
    return true;
}

} // namespace playback::platform::windows
