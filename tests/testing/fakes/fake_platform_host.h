#pragma once

#include "playback/ports/PlatformHost.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

struct VtablePatchRecord {
    void** slot{nullptr};
    void*  newFn{nullptr};
    void*  oldFn{nullptr};
};

class FakePlatformHost final : public ports::IPlatformHost {
public:
    FakePlatformHost() = default;

    explicit FakePlatformHost(std::filesystem::path root)
    : modDirectory(std::move(root)),
      dataDirectory(modDirectory / "data"),
      configDirectory(modDirectory / "config") {}

    [[nodiscard]] std::filesystem::path modDir() const override { return modDirectory; }
    [[nodiscard]] std::filesystem::path dataDir() const override { return dataDirectory; }
    [[nodiscard]] std::filesystem::path configDir() const override { return configDirectory; }
    [[nodiscard]] std::filesystem::path exportRootDir() const override { return exportRootDirectory; }

    [[nodiscard]] configuration::Config& config() override { return hostConfig; }

    void log(ports::LogLevel level, std::string_view message) const override {
        logs.emplace_back(level, std::string(message));
    }

    [[nodiscard]] ports::PlatformTraits traits() const noexcept override { return hostTraits; }

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override {
        if (slot == nullptr) {
            return false;
        }
        void* const previous = *slot;
        if (oldFnOut != nullptr) {
            *oldFnOut = previous;
        }
        *slot = newFn;
        vtablePatches.push_back(VtablePatchRecord{slot, newFn, previous});
        return true;
    }

    void requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) override {
        filePickRequests.push_back(std::move(request));
        if (callback) {
            callback(nextFilePickResult);
        }
    }

    bool revealPath(std::filesystem::path const& path) override {
        revealedPaths.push_back(path);
        return revealResult;
    }

    [[nodiscard]] ports::UiFontPaths uiFontPaths() const override { return fontPaths; }

    bool requestDeferredWindowClose(void* nativeWindow) override {
        deferredCloseWindows.push_back(nativeWindow);
        return deferredCloseResult;
    }

    [[nodiscard]] std::string currentGameVersion() const override { return gameVersion; }

    [[nodiscard]] int currentProtocolVersion() const override { return protocolVersion; }

    std::filesystem::path modDirectory;
    std::filesystem::path dataDirectory;
    std::filesystem::path configDirectory;
    std::filesystem::path exportRootDirectory;
    configuration::Config hostConfig;
    ports::PlatformTraits hostTraits{
        .defaultInputMode           = ports::InputMode::MouseKeyboard,
        .hasDesktopWindow           = true,
        .supportsExternalProcess    = true,
        .caseSensitiveFs            = false,
        .supportsFilePicker         = true,
        .supportsRevealPath         = true,
        .supportsVideoEncoding      = true,
        .supportsGameAudioCapture   = true,
        .supportsExternalAudio      = true,
        .usesOverlayViewport        = false,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = true,
        .supportsHideParticles      = true,
    };
    ports::UiFontPaths fontPaths;
    std::string        gameVersion;
    int                protocolVersion{0};

    mutable std::vector<std::pair<ports::LogLevel, std::string>> logs;
    std::vector<std::filesystem::path>                           revealedPaths;
    std::vector<ports::FilePickRequest>                          filePickRequests;
    std::vector<void*>                                           deferredCloseWindows;
    std::vector<VtablePatchRecord>                               vtablePatches;

    std::optional<std::filesystem::path> nextFilePickResult;
    bool                                 revealResult{true};
    bool                                 deferredCloseResult{true};
};

class ScopedFakePlatformHost {
public:
    explicit ScopedFakePlatformHost(FakePlatformHost& host) noexcept : mPrevious(ports::tryPlatformHost()) {
        ports::setPlatformHost(&host);
    }

    ~ScopedFakePlatformHost() { ports::setPlatformHost(mPrevious); }

    ScopedFakePlatformHost(ScopedFakePlatformHost const&)            = delete;
    ScopedFakePlatformHost& operator=(ScopedFakePlatformHost const&) = delete;

private:
    ports::IPlatformHost* mPrevious{nullptr};
};

} // namespace playback::testing::fakes
