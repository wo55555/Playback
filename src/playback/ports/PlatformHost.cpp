#include "playback/ports/PlatformHost.h"

#include <atomic>

namespace playback::ports {

namespace {

class DefaultFallbackPlatformHost final : public IPlatformHost {
public:
    [[nodiscard]] std::filesystem::path modDir() const override { return std::filesystem::current_path(); }

    [[nodiscard]] std::filesystem::path dataDir() const override { return std::filesystem::current_path() / "data"; }

    [[nodiscard]] std::filesystem::path configDir() const override {
        return std::filesystem::current_path() / "config";
    }

    [[nodiscard]] configuration::Config& config() override { return mConfig; }

    void log(LogLevel, std::string_view) const override {}

    [[nodiscard]] PlatformTraits traits() const noexcept override { return {}; }

    [[nodiscard]] std::string currentGameVersion() const override { return {}; }

    [[nodiscard]] int currentProtocolVersion() const override { return 0; }

    [[nodiscard]] std::filesystem::path exportRootDir() const override { return {}; }

    bool patchVtableSlot(void**, void*, void**) override { return false; }

    void requestFilePick(FilePickRequest, FilePickCallback callback) override {
        if (callback) callback(std::nullopt);
    }

    bool revealPath(std::filesystem::path const&) override { return false; }

    [[nodiscard]] UiFontPaths uiFontPaths() const override { return {}; }

    bool requestDeferredWindowClose(void*) override { return false; }

private:
    configuration::Config mConfig;
};

std::atomic<IPlatformHost*> gPlatformHost{nullptr};

} // namespace

void setPlatformHost(IPlatformHost* host) noexcept { gPlatformHost.store(host, std::memory_order_release); }

IPlatformHost* tryPlatformHost() noexcept { return gPlatformHost.load(std::memory_order_acquire); }

IPlatformHost& platformHost() {
    if (auto* host = gPlatformHost.load(std::memory_order_acquire)) {
        return *host;
    }
    static DefaultFallbackPlatformHost fallback;
    return fallback;
}

} // namespace playback::ports
