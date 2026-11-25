#pragma once

#include "playback/ports/PlatformHost.h"

namespace playback {
class Playback;
}

namespace playback::platform::windows {

class WindowsPlatformHost final : public ports::IPlatformHost {
public:
    explicit WindowsPlatformHost(Playback& owner) noexcept;

    [[nodiscard]] std::filesystem::path modDir() const override;
    [[nodiscard]] std::filesystem::path dataDir() const override;
    [[nodiscard]] std::filesystem::path configDir() const override;

    [[nodiscard]] configuration::Config& config() override;

    void log(ports::LogLevel level, std::string_view message) const override;

    [[nodiscard]] ports::PlatformTraits traits() const noexcept override;

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override;

private:
    Playback& mOwner;
};

} // namespace playback::platform::windows
