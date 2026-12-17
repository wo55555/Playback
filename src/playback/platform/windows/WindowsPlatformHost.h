#pragma once

#include "playback/ports/PlatformHost.h"

#include <memory>

namespace playback {
class Playback;
}

namespace playback::platform::windows {

class WindowsPlatformHost final : public ports::IPlatformHost {
public:
    explicit WindowsPlatformHost(Playback& owner) noexcept;
    ~WindowsPlatformHost() override;

    // Called by the mod lifecycle thread, outside the loader lock and picker callbacks.
    void startup();
    void shutdown();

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
    struct PickerGuard;

    Playback&                    mOwner;
    std::shared_ptr<PickerGuard> mPickerGuard;
};

} // namespace playback::platform::windows
