#pragma once

#include "WindowsNativeEntitySampler.h"
#include "WindowsNativeSnapshotState.h"
#include "WindowsNativeTerrainCapture.h"
#include "WindowsNativeViewSampler.h"
#include "WindowsNativeWorldSnapshotSource.h"
#include "WindowsResourcePackSource.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/platform/PlatformFactory.h"
#include "playback/platform/windows/runtime/WindowsGameRuntime.h"

#include <mutex>

namespace playback::integration {
class ICompatRecorderSource;
}

namespace playback::platform::windows::recording {

class WindowsRecordingHost final : public platform::IRecordingHost {
public:
    WindowsRecordingHost();
    ~WindowsRecordingHost() override;

    [[nodiscard]] bool hookNetwork(bool enable) override;
    void               onLevelStartJoin() override;
    void               onLevelJoined(Level& level) override;
    void               onLevelExit() override;
    void               attachForEnable(std::function<bool()> isReplayModeProvider) override;
    void               prepareForDisable() override;
    void               setThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) override;
    [[nodiscard]] ports::IRecordingSession* recordingSession() noexcept override;

    bool                                            startOrResume();
    bool                                            pause();
    bool                                            stopAndSave();
    bool                                            finishToPending();
    void                                            discard();
    [[nodiscard]] bool                              isActive() const noexcept;
    [[nodiscard]] bool                              isPaused() const noexcept;
    [[nodiscard]] bool                              isThumbnailPending() const noexcept;
    [[nodiscard]] uint64_t                          recordedTicks() const noexcept;
    [[nodiscard]] core::recording::RecordingEngine& engine() noexcept { return mEngine; }
    void                                            drainRuntimeTasks();

private:
    // Native sources outlive the engine and its export worker.
    WindowsGameRuntime                                  mRuntime;
    WindowsNativeSnapshotState                          mSnapshotState;
    WindowsNativeViewSampler                            mViewSampler;
    WindowsNativeWorldSnapshotSource                    mWorldSnapshot{mSnapshotState, mViewSampler};
    WindowsNativeEntitySampler                          mEntitySampler;
    WindowsNativeTerrainCapture                         mTerrainCapture;
    WindowsResourcePackSource                           mResourcePackSource;
    std::mutex                                          mThumbnailMutex;
    visuals::ReplayThumbnailCaptureProvider*            mThumbnailProvider{};
    core::recording::RecordingEngine                    mEngine{game::activeContext()};
    std::unique_ptr<integration::ICompatRecorderSource> mCompatRecorderSource;
    bool                                                mAttached{false};
};

[[nodiscard]] WindowsRecordingHost* tryActiveRecordingHost() noexcept;

} // namespace playback::platform::windows::recording
