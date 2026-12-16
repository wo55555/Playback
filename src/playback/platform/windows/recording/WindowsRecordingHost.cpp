#include "WindowsRecordingHost.h"

#include "WindowsChunkMutationBarrier.h"
#include "WindowsNativeCaptureEvents.h"
#include "playback/integration/CompatClock.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"

#include <atomic>
#include <utility>

namespace playback::platform::windows::recording {
namespace {

std::atomic<WindowsRecordingHost*> gActiveHost{nullptr};

class WindowsCompatRecorderSource final : public integration::ICompatRecorderSource {
public:
    explicit WindowsCompatRecorderSource(core::recording::RecordingEngine& engine) noexcept : mEngine(engine) {}

    [[nodiscard]] bool    isRecordingActive() const noexcept override { return mEngine.isActive(); }
    [[nodiscard]] bool    isRecordingPaused() const noexcept override { return mEngine.isPaused(); }
    [[nodiscard]] int64_t recordingCurrentTick() const noexcept override { return mEngine.getCurrentTick(); }

    bool recordModData(
        std::string_view         name,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    ) override {
        return mEngine.recordModData(name, kind, version, actorRuntimeId, payload);
    }

private:
    core::recording::RecordingEngine& mEngine;
};

} // namespace

WindowsRecordingHost* tryActiveRecordingHost() noexcept { return gActiveHost.load(std::memory_order_acquire); }

WindowsRecordingHost::WindowsRecordingHost()
: mCompatRecorderSource(std::make_unique<WindowsCompatRecorderSource>(mEngine)) {
    attachForEnable({});
}

WindowsRecordingHost::~WindowsRecordingHost() { prepareForDisable(); }

void WindowsRecordingHost::attachForEnable(std::function<bool()> isReplayModeProvider) {
    mBackend.setReplayModeProvider(std::move(isReplayModeProvider));
    mRuntime.setFovProvider(&WindowsNativeViewSampler::latestRenderedFov);
    mTerrainCapture.setParallelRunner([this](std::size_t helpers, std::function<void()> const& work) {
        mWorldSnapshot.runParallel(helpers, work);
    });
    mSnapshotState.setDimensionChangedCallback([this](int32_t oldDim, int32_t) {
        mTerrainCapture.onDimensionChanged(oldDim);
    });

    auto& events = WindowsNativeCaptureEvents::instance();
    events.setRuntime(&mRuntime);
    events.setTerrainCapture(&mTerrainCapture);
    events.setSnapshotState(&mSnapshotState);
    mBackend.setNativePorts({
        .worldSnapshot      = &mWorldSnapshot,
        .snapshotState      = &mSnapshotState,
        .entitySampler      = &mEntitySampler,
        .viewSampler        = &mViewSampler,
        .captureEvents      = &events,
        .terrainCapture     = &mTerrainCapture,
        .resourcePackSource = &mResourcePackSource,
    });
    mEngine.attachPacketObserver();
    integration::setCompatRecorderSource(mCompatRecorderSource.get());
    mAttached = true;
    gActiveHost.store(this, std::memory_order_release);
}

void WindowsRecordingHost::prepareForDisable() {
    if (!std::exchange(mAttached, false)) return;
    if (mEngine.isActive() || mEngine.hasPendingRecording()) stopAndSave();
    mEngine.waitForExport();
    mEngine.releaseWorkerPool();
    mBackend.setThumbnailProvider(nullptr);
    mBackend.setReplayModeProvider({});
    mEngine.detachPacketObserver();
    if (integration::compatRecorderSource() == mCompatRecorderSource.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
    auto* expected = this;
    if (gActiveHost.compare_exchange_strong(expected, nullptr)) {
        auto& events = WindowsNativeCaptureEvents::instance();
        events.setRuntime(nullptr);
        events.setTerrainCapture(nullptr);
        events.setSnapshotState(nullptr);
    }
}

bool WindowsRecordingHost::hookNetwork(bool enable) { return windows::recording::hookNetwork(enable); }

void WindowsRecordingHost::onLevelStartJoin() {
    ChunkMutationBarrier::setActiveLevel(nullptr);
    mBackend.onWorldSessionChanged(mRuntime.bumpWorldSession());
}

void WindowsRecordingHost::onLevelJoined(Level& level) {
    ChunkMutationBarrier::setActiveLevel(game::compat::asClientLevel(level));
    mEngine.syncPassiveCapture(true, mBackend.isReplayMode());
}

void WindowsRecordingHost::onLevelExit() {
    mEngine.onWorldExited();
    onLevelStartJoin();
}

void WindowsRecordingHost::setThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) {
    mBackend.setThumbnailProvider(provider);
}

ports::IRecordingSession* WindowsRecordingHost::recordingSession() noexcept { return &mEngine; }

bool     WindowsRecordingHost::startOrResume() { return isPaused() ? mEngine.resume() : mEngine.startRecording(); }
bool     WindowsRecordingHost::pause() { return mEngine.pause(); }
bool     WindowsRecordingHost::stopAndSave() { return mEngine.stopAndSave(); }
bool     WindowsRecordingHost::finishToPending() { return mEngine.finishToPending(); }
void     WindowsRecordingHost::discard() { mEngine.discard(); }
bool     WindowsRecordingHost::isActive() const noexcept { return mEngine.isActive(); }
bool     WindowsRecordingHost::isPaused() const noexcept { return mEngine.isPaused(); }
bool     WindowsRecordingHost::isThumbnailPending() const noexcept { return mEngine.isThumbnailPending(); }
uint64_t WindowsRecordingHost::recordedTicks() const noexcept { return static_cast<uint64_t>(mEngine.recordedTicks()); }

void WindowsRecordingHost::onClientTick() {
    onClientUpdate();
    mEngine.endTick(false);
}

void WindowsRecordingHost::onClientUpdate() {
    mRuntime.markGameThread();
    mRuntime.drainGameThreadTasks();
}

} // namespace playback::platform::windows::recording
