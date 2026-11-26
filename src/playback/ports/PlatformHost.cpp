#include "playback/ports/PlatformHost.h"

#include "playback/ports/GameChrome.h"
#include "playback/ports/MediaBackend.h"
#include "playback/ports/OverlayBackend.h"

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

std::atomic<IPlatformHost*>   gPlatformHost{nullptr};
std::atomic<IMediaBackend*>   gMediaBackend{nullptr};
std::atomic<IOverlayBackend*> gOverlayBackend{nullptr};
std::atomic<IGameChrome*>     gGameChrome{nullptr};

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

void setMediaBackend(IMediaBackend* backend) noexcept { gMediaBackend.store(backend, std::memory_order_release); }

IMediaBackend* tryMediaBackend() noexcept { return gMediaBackend.load(std::memory_order_acquire); }

void setOverlayBackend(IOverlayBackend* backend) noexcept {
    gOverlayBackend.store(backend, std::memory_order_release);
}

IOverlayBackend* tryOverlayBackend() noexcept { return gOverlayBackend.load(std::memory_order_acquire); }

void setGameChrome(IGameChrome* chrome) noexcept { gGameChrome.store(chrome, std::memory_order_release); }

IGameChrome* tryGameChrome() noexcept { return gGameChrome.load(std::memory_order_acquire); }

} // namespace playback::ports
