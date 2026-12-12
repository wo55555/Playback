#pragma once

#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <mutex>
#include <string>

namespace pl::log {
class Logger;
} // namespace pl::log

namespace playback::platform::android {

class AndroidPlatformHost final : public ports::IPlatformHost {
public:
    explicit AndroidPlatformHost(std::filesystem::path modDir, pl::log::Logger* logger = nullptr);
    ~AndroidPlatformHost() override = default;

    [[nodiscard]] std::filesystem::path modDir() const override;
    [[nodiscard]] std::filesystem::path dataDir() const override;
    [[nodiscard]] std::filesystem::path configDir() const override;
    [[nodiscard]] std::filesystem::path exportRootDir() const override;

    [[nodiscard]] configuration::Config& config() override;

    void log(ports::LogLevel level, std::string_view message) const override;

    [[nodiscard]] ports::PlatformTraits traits() const noexcept override;
    void                                setGameAudioCaptureSupported(bool supported) noexcept;

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override;

    void requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) override;
    bool revealPath(std::filesystem::path const& path) override;
    [[nodiscard]] ports::UiFontPaths uiFontPaths() const override;
    bool                             requestDeferredWindowClose(void* nativeWindow) override;

    void                      setRuntimeVersionInfo(std::string gameVersion, int protocolVersion);
    [[nodiscard]] std::string currentGameVersion() const override;
    [[nodiscard]] int         currentProtocolVersion() const override;

    void onActivityPause();
    void onActivityResume();

    bool loadConfig();
    bool saveConfig() const;

private:
    std::atomic<bool>  mGameAudioCaptureSupported{false};
    mutable std::mutex mVersionMutex;
    std::string        mRuntimeGameVersion;
    int                mRuntimeProtocolVersion{0};

    void ensureDirectories() const;

    std::filesystem::path mModDir;
    std::filesystem::path mDataDir;
    std::filesystem::path mConfigDir;
    configuration::Config mConfig;
    pl::log::Logger*      mLogger{nullptr};
};

} // namespace playback::platform::android
