#pragma once

#include "playback/ports/NativeRecordingPorts.h"

#include <chrono>
#include <memory>

namespace ll::thread {
class ThreadPoolExecutor;
}

namespace playback::platform::windows::recording {

class WindowsNativeSnapshotState;

class WindowsNativeWorldSnapshotSource final : public ports::INativeWorldSnapshotSource {
public:
    WindowsNativeWorldSnapshotSource(
        WindowsNativeSnapshotState&      snapshotState,
        ports::INativeViewSampler const& viewSampler
    );
    ~WindowsNativeWorldSnapshotSource() override;

    std::string currentWorldName() const override;
    bool        isInWorldForThumbnail() const noexcept override;
    bool        supportsPersistentCrossVersion() const noexcept override { return true; }
    bool        supportsAsyncExport() const noexcept override { return true; }
    std::optional<core::format::SerializedPacket> synthesizeItemRegistryPacket() const override;
    void                           onRecordingStarted(ports::RecordingSessionIdentity const& session) override;
    void                           onRecordingStopped() override;
    void                           onRecordingAborted() override;
    ports::RecordingSnapshotStatus stepInitialSnapshot(
        ports::NativeSnapshotRequest const& request,
        ports::RecordingSnapshotBundle&     out,
        std::string*                        error
    ) override;
    bool beginRotationSnapshot(ports::NativeSnapshotRequest const& request, std::string* error) override;
    ports::RecordingSnapshotStatus stepRotationSnapshot(
        ports::NativeSnapshotRequest const& request,
        ports::RecordingSnapshotBundle&     out,
        bool                                finalPass,
        std::string*                        error
    ) override;
    void discardRotationSnapshot() override;
    void releaseWorkerPool() override;
    void runParallel(std::size_t helpers, std::function<void()> const& work);

private:
    struct SnapshotColumnsJob;
    using Status = ports::RecordingSnapshotStatus;

    void        resetSession();
    bool        isDimensionLoading() const;
    Status      prepareSnapshotColumns(SnapshotColumnsJob& job, SnapshotColumnsJob const* background);
    static void serializeSnapshotColumns(SnapshotColumnsJob& job);
    void        runSnapshotColumns(SnapshotColumnsJob& job);
    bool        runRotationSlice();
    Status      launchRotationSnapshot(bool initial);
    Status      beginSnapshotFinalPass();
    Status finishRotationSnapshot(ports::LocalPlayerRemapSpec const& remapSpec, ports::RecordingSnapshotBundle& out);
    Status stepSnapshot(
        ports::NativeSnapshotRequest const& request,
        ports::RecordingSnapshotBundle&     out,
        bool                                initial,
        bool                                finishNow,
        std::string*                        error
    );

    WindowsNativeSnapshotState&                     mSnapshotState;
    ports::INativeViewSampler const&                mViewSampler;
    std::unique_ptr<ll::thread::ThreadPoolExecutor> mWorkerPool;
    std::unique_ptr<SnapshotColumnsJob>             mRotationJob;
    std::string                                     mSnapshotFailure;
    std::chrono::steady_clock::duration             mLongestSnapshotStall{};
};

} // namespace playback::platform::windows::recording
