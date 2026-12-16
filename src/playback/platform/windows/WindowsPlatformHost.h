#pragma once

#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <memory>

namespace playback {
class Playback;
}

namespace playback::platform::windows {

class WindowsPlatformHost final : public ports::IPlatformHost {
public:
    explicit WindowsPlatformHost(Playback& owner) noexcept;
    ~WindowsPlatformHost() override;

    [[nodiscard]] std::filesystem::path modDir() const override;
    [[nodiscard]] std::filesystem::path dataDir() const override;
    [[nodiscard]] std::filesystem::path configDir() const override;

    [[nodiscard]] configuration::Config& config() override;

    void log(ports::LogLevel level, std::string_view message) const override;

    [[nodiscard]] ports::PlatformTraits traits() const noexcept override;

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override;

    void requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) override;
    bool revealPath(std::filesystem::path const& path) override;
    [[nodiscard]] ports::UiFontPaths uiFontPaths() const override;
    bool                             requestDeferredWindowClose(void* nativeWindow) override;

    [[nodiscard]] std::filesystem::path exportRootDir() const override;
    [[nodiscard]] std::string           currentGameVersion() const override;
    [[nodiscard]] int                   currentProtocolVersion() const override;

private:
    struct PickerGuard {
        std::atomic<bool> active{false};
        std::atomic<bool> shutdown{false};
    };

    Playback&                    mOwner;
    std::shared_ptr<PickerGuard> mPickerGuard;
};

} // namespace playback::platform::windows
