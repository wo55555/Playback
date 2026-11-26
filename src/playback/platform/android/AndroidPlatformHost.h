#pragma once

#include "playback/ports/PlatformHost.h"

namespace playback {
class Playback;
} // namespace playback

namespace playback::platform::android {

class AndroidPlatformHost final : public ports::IPlatformHost {
public:
    explicit AndroidPlatformHost(Playback& owner) noexcept;
    ~AndroidPlatformHost() override = default;

    [[nodiscard]] std::filesystem::path modDir() const override;
    [[nodiscard]] std::filesystem::path dataDir() const override;
    [[nodiscard]] std::filesystem::path configDir() const override;

    [[nodiscard]] configuration::Config& config() override;

    void log(ports::LogLevel level, std::string_view message) const override;

    [[nodiscard]] ports::PlatformTraits traits() const noexcept override;

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override;

    void                             requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) override;
    bool                             revealPath(std::filesystem::path const& path) override;
    [[nodiscard]] ports::UiFontPaths uiFontPaths() const override;
    bool                             requestDeferredWindowClose(void* nativeWindow) override;

    void onActivityPause();
    void onActivityResume();

private:
    Playback& mOwner;
};

} // namespace playback::platform::android
