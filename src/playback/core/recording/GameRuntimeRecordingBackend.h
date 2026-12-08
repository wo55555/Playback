#pragma once

#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingBackend.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <vector>

namespace playback::core::recording {

// Passive-capture recording backend adapter backed by ports::IGameRuntime.
class GameRuntimeRecordingBackend final : public ports::IRecordingBackend {
public:
    using ThumbnailPngCaptureFn = std::function<std::vector<uint8_t>()>;

    explicit GameRuntimeRecordingBackend(ports::IGameRuntime& runtime);

    void setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn);
    void setReplayModeProvider(std::function<bool()> fn);

    [[nodiscard]] ports::RecordingBackendCapabilities capabilities() const noexcept override;
    [[nodiscard]] bool                                isReplayMode() const noexcept override;
    [[nodiscard]] bool                                isInWorld() const noexcept override;
    [[nodiscard]] ports::LivePose                     readLivePose() const override;

    void setInboundPacketObserver(ports::IGameRuntime::InboundPacketObserver observer) override;
    void setPacketCaptureEnabled(bool enabled) override;

    [[nodiscard]] bool hasThumbnailProvider() const noexcept override;
    [[nodiscard]] bool saveCapturedThumbnailPng(std::filesystem::path const& outPath) override;

private:
    ports::IGameRuntime&  mRuntime;
    mutable std::mutex    mMutex;
    ThumbnailPngCaptureFn mThumbnailCaptureFn;
    std::function<bool()> mReplayModeFn;
};

} // namespace playback::core::recording
