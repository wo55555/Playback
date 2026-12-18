#include "WindowsRecordingHost.h"

#include "WindowsChunkMutationBarrier.h"
#include "WindowsNativeCaptureEvents.h"
#include "playback/integration/CompatClock.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/mc/WindowsProviderBindings.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <utility>

namespace playback::platform::windows::recording {
namespace {

std::atomic<WindowsRecordingHost*> gActiveHost{nullptr};

void dispatchInbound(uint16_t id, std::string_view bytes, std::optional<uint32_t> mode) {
    // Native reconstructions replace missing inbound data. The synthetic flag excludes replay injections.
    mc::dispatchPacket(
        game::activeContext(),
        {
            .packetId          = id,
            .data              = reinterpret_cast<uint8_t const*>(bytes.data()),
            .size              = bytes.size(),
            .serializationMode = mode,
        }
    );
}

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
: mCompatRecorderSource(std::make_unique<WindowsCompatRecorderSource>(mEngine)) {}

WindowsRecordingHost::~WindowsRecordingHost() { prepareForDisable(); }

void WindowsRecordingHost::attachForEnable(std::function<bool()> isReplayModeProvider) {
    mEngine.setReplayModeProvider(std::move(isReplayModeProvider));
    if (mAttached) return;
    mRuntime.markGameThread();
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
    mc::WindowsRecordingBindings bindings;
    bindings.runtime        = &mRuntime;
    bindings.recordingPorts = {
        .worldSnapshot      = &mWorldSnapshot,
        .snapshotState      = &mSnapshotState,
        .entitySampler      = &mEntitySampler,
        .viewSampler        = &mViewSampler,
        .captureEvents      = &events,
        .terrainCapture     = &mTerrainCapture,
        .resourcePackSource = &mResourcePackSource,
    };
    bindings.enqueueGameThread = [this](std::function<void()> task) { mRuntime.enqueueGameThread(std::move(task)); };
    bindings.isOnGameThread    = [this] { return mRuntime.isOnGameThread(); };
    bindings.protocolVersion   = [] { return ports::platformHost().currentProtocolVersion(); };
    bindings.requestThumbnailCapture = [this](uint64_t id, std::function<void(game::FrameCaptureReceipt)> done) {
        std::lock_guard lock(mThumbnailMutex);
        auto*           renderer = dynamic_cast<::playback::editor::graphics::ImGuiRenderer*>(mThumbnailProvider);
        return renderer && renderer->requestThumbnailReceipt(id, std::move(done));
    };
    bindings.hasThumbnailCapture = [this] {
        std::lock_guard lock(mThumbnailMutex);
        return dynamic_cast<::playback::editor::graphics::ImGuiRenderer*>(mThumbnailProvider) != nullptr;
    };
    mc::attachWindowsBindings(game::activeContext(), std::move(bindings));
    mRuntime.setInboundPacketObserver([](ports::ObservedInboundPacket const& packet) {
        dispatchInbound(packet.packetId, packet.payload, packet.serializationMode);
    });
    events.setSynthesizedPacketSink(dispatchInbound);
    events.setDimensionTransitionSink([](int32_t id) {
        mc::dispatchDimensionTransitionPending(game::activeContext(), id);
    });
    events.setLocalViewFrameSink([](float alpha) { mc::dispatchLocalViewFrame(game::activeContext(), alpha); });
    events.setMemorySoundSink([](auto... args) {
        mc::dispatchMemorySound(game::activeContext(), game::MemorySoundEvent{args...});
    });
    integration::setCompatRecorderSource(mCompatRecorderSource.get());
    mAttached = true;
    gActiveHost.store(this, std::memory_order_release);
}

void WindowsRecordingHost::prepareForDisable() {
    if (!std::exchange(mAttached, false)) return;
    mRuntime.setInboundPacketObserver({});
    mRuntime.setPacketCaptureEnabled(false);
    setThumbnailCaptureProvider(nullptr);
    mEngine.setReplayModeProvider({});
    if (integration::compatRecorderSource() == mCompatRecorderSource.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
    auto* expected = this;
    if (gActiveHost.compare_exchange_strong(expected, nullptr)) {
        auto& events = WindowsNativeCaptureEvents::instance();
        events.setCaptureActive(false, false);
        events.setSynthesizedPacketSink({});
        events.setDimensionTransitionSink({});
        events.setLocalViewFrameSink({});
        events.setMemorySoundSink({});
        events.setRuntime(nullptr);
        events.setTerrainCapture(nullptr);
        events.setSnapshotState(nullptr);
        mc::detachWindowsBindings(game::activeContext());
    }
}

bool WindowsRecordingHost::hookNetwork(bool enable) { return windows::recording::hookNetwork(enable); }

void WindowsRecordingHost::onLevelStartJoin() {
    ChunkMutationBarrier::setActiveLevel(nullptr);
    // Give pre-join packets the new identity without reporting a second world exit.
    mRuntime.bumpWorldSession();
}

void WindowsRecordingHost::onLevelJoined(Level& level) {
    ChunkMutationBarrier::setActiveLevel(game::compat::asClientLevel(level));
    mRuntime.markGameThread();
    auto& context   = game::activeContext();
    auto  session   = game::client::sessionState(context);
    session.inWorld = true;
    mc::dispatchSessionChanged(context, session);
}

void WindowsRecordingHost::onLevelExit() {
    ChunkMutationBarrier::setActiveLevel(nullptr);
    game::SessionState session;
    session.guard.sessionId = mRuntime.bumpWorldSession();
    mc::dispatchSessionChanged(game::activeContext(), session);
}

void WindowsRecordingHost::setThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) {
    std::lock_guard lock(mThumbnailMutex);
    if (provider == mThumbnailProvider) return;
    if (mThumbnailProvider) mThumbnailProvider->cancelReplayThumbnailCapture(0);
    mThumbnailProvider = provider;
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

void WindowsRecordingHost::drainRuntimeTasks() {
    mRuntime.markGameThread();
    mRuntime.drainGameThreadTasks();
}

} // namespace playback::platform::windows::recording
