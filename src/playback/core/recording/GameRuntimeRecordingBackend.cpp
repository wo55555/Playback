#include "playback/core/recording/GameRuntimeRecordingBackend.h"

#include <fstream>
#include <system_error>
#include <utility>

namespace playback::core::recording {

GameRuntimeRecordingBackend::GameRuntimeRecordingBackend(ports::IGameRuntime& runtime) : mRuntime(runtime) {}

void GameRuntimeRecordingBackend::setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn) {
    std::lock_guard lock(mMutex);
    mThumbnailCaptureFn = std::move(fn);
}

void GameRuntimeRecordingBackend::setReplayModeProvider(std::function<bool()> fn) {
    std::lock_guard lock(mMutex);
    mReplayModeFn = std::move(fn);
}

ports::RecordingBackendCapabilities GameRuntimeRecordingBackend::capabilities() const noexcept {
    return ports::RecordingBackendCapabilities{
        .packetCapture                  = mRuntime.capabilities().packetCapture,
        .liveWorldSnapshot              = false,
        .supportsPersistentCrossVersion = false,
        .supportsResourcePackEmbed      = false,
        .supportsAsyncExport            = false,
    };
}

bool GameRuntimeRecordingBackend::isReplayMode() const noexcept {
    try {
        std::function<bool()> fn;
        {
            std::lock_guard lock(mMutex);
            fn = mReplayModeFn;
        }
        return fn ? fn() : false;
    } catch (...) {
        return false;
    }
}

bool GameRuntimeRecordingBackend::isInWorld() const noexcept { return mRuntime.isInWorld() || mRuntime.isInServer(); }

ports::LivePose GameRuntimeRecordingBackend::readLivePose() const { return mRuntime.readLivePose(); }

void GameRuntimeRecordingBackend::setInboundPacketObserver(ports::IGameRuntime::InboundPacketObserver observer) {
    mRuntime.setInboundPacketObserver(std::move(observer));
}

void GameRuntimeRecordingBackend::setPacketCaptureEnabled(bool enabled) { mRuntime.setPacketCaptureEnabled(enabled); }

bool GameRuntimeRecordingBackend::hasThumbnailProvider() const noexcept {
    try {
        std::lock_guard lock(mMutex);
        return static_cast<bool>(mThumbnailCaptureFn);
    } catch (...) {
        return false;
    }
}

bool GameRuntimeRecordingBackend::saveCapturedThumbnailPng(std::filesystem::path const& outPath) {
    if (outPath.empty()) {
        return false;
    }

    ThumbnailPngCaptureFn fn;
    {
        std::lock_guard lock(mMutex);
        fn = mThumbnailCaptureFn;
    }
    if (!fn) {
        return false;
    }

    std::vector<uint8_t> const bytes = fn();
    if (bytes.empty()) {
        return false;
    }

    std::error_code ec;
    if (auto const parent = outPath.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    std::filesystem::path tmpPath  = outPath;
    tmpPath                       += ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

} // namespace playback::core::recording
