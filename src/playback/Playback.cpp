#include "playback/Playback.h"

#include "playback/core/recording/Recorder.h"
#include "playback/core/replay/Replayer.h"
#include "playback/editor/EditorRuntimeHost.h"
#include "playback/exporting/ExportSession.h"
#include "playback/game/System.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/integration/CompatClock.h"
#include "playback/utils/Log.h"

namespace playback {
namespace {
game::Status busy(char const* reason) {
    return game::makeError(game::ErrorCode::Busy, {}, "Playback.stop", reason);
}
} // namespace

// Keep the adapter stable across stops: a caller may already have loaded the source.
class Playback::CompatRecorderAdapter final : public integration::ICompatRecorderSource {
public:
    void bind(core::recording::Recorder* recorder) noexcept {
        std::lock_guard lock(mMutex);
        mRecorder = recorder;
    }
    bool isRecordingActive() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->isRecording();
    }
    bool isRecordingPaused() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->isPaused();
    }
    int64_t recordingCurrentTick() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder ? mRecorder->getCurrentTick() : 0;
    }
    bool recordModData(
        std::string_view channelName, uint32_t kind, uint32_t version, int64_t actorRuntimeId,
        std::span<uint8_t const> payload
    ) override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->recordModData(channelName, kind, version, actorRuntimeId, payload);
    }

private:
    mutable std::mutex mMutex;
    core::recording::Recorder* mRecorder{};
};

Playback::Playback(game::Context& context)
: mContext(context), mCompatRecorderAdapter(std::make_unique<CompatRecorderAdapter>()) {}

Playback::~Playback() {
    bool abrupt;
    {
        std::lock_guard lock(mMutex);
        abrupt = mAbruptExit;
        if (!abrupt && mState == LifecycleState::Stopped) return;
    }
    try {
        if (!abrupt && game::isOk(stop())) return;
    } catch (...) {}
    // A process-exit destructor cannot wait for another owner or tear down live workers.
    releaseForAbruptExit();
    (void)mEditor.release();
    (void)mExport.release();
    (void)mReplayer.release();
    (void)mCompatRecorderAdapter.release();
    (void)mRecorder.release();
}

void Playback::destroyOwners() noexcept {
    decltype(mEventSubscriptions) subscriptions;
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) return;
        if (mAccepting) mAccepting->store(false);
        if (mOwnersAlive) mOwnersAlive->store(false, std::memory_order_release);
        subscriptions.swap(mEventSubscriptions);
    }
    subscriptions.clear();
    mCapabilityTracker.reset();
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) {
            mCapabilityTracker.invalidate();
            return;
        }
    }
    if (integration::compatRecorderSource() == mCompatRecorderAdapter.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
    mCompatRecorderAdapter->bind(nullptr);
    mEditor.reset();
    mExport.reset();
    mReplayer.reset();
    mRecorder.reset();
    mFeatureHost.reset();
}

LifecycleState Playback::state() const noexcept {
    std::lock_guard lock(mMutex);
    return mState;
}
bool Playback::isRunning() const noexcept { return state() == LifecycleState::Running; }
std::optional<LiveEditorBinding> Playback::editorBinding() noexcept {
    std::lock_guard lock(mMutex);
    if (mState != LifecycleState::Running) return std::nullopt;
    return LiveEditorBinding{mEditor->binding(), *mReplayer};
}
bool Playback::isStopping() const noexcept {
    std::lock_guard lock(mMutex);
    return mAbruptExit || mState == LifecycleState::Stopping || mState == LifecycleState::StoppingDeferred;
}
bool Playback::isSettled() const {
    // Abrupt exit stops admission without draining or destroying the owners.
    std::lock_guard lock(mMutex);
    return !mAbruptExit && mState == LifecycleState::Stopped;
}
std::uint64_t Playback::generation() const noexcept {
    std::lock_guard lock(mMutex);
    return mGeneration;
}

void Playback::subscribeEvents() {
    auto guarded = [ownersAlive = mOwnersAlive](auto handler) {
        return [ownersAlive, handler](auto const& value) {
            if (!ownersAlive->load(std::memory_order_acquire)) return;
            handler(value);
        };
    };
    auto& subscriptions = mEventSubscriptions;
    subscriptions.reserve(8);
    subscriptions.push_back(mGameBus.subscribeTick(guarded([this](auto const& v) { onTick(v); })));
    subscriptions.push_back(mGameBus.subscribeClientUpdate(guarded([this](auto const& v) { onClientUpdate(v); })));
    subscriptions.push_back(mGameBus.subscribePacket(guarded([this](auto const& v) { onPacket(v); })));
    subscriptions.push_back(
        mLifecycleBus.subscribeSessionChanged(guarded([this](auto const& v) { onSessionChanged(v); }))
    );
    subscriptions.push_back(
        mLifecycleBus.subscribeCapabilitiesChanged(guarded([this](auto const& v) { onCapabilitiesChanged(v); }))
    );
    subscriptions.push_back(
        mLifecycleBus.subscribeDimensionPending(guarded([this](std::int32_t v) { mRecorder->onDimensionPending(v); }))
    );
    subscriptions.push_back(
        mGameBus.subscribeLocalViewSample(guarded([this](float v) { mRecorder->onLocalViewSample(v); }))
    );
    subscriptions.push_back(
        mGameBus.subscribeMemorySound(guarded([this](auto const& v) { mRecorder->onMemorySound(v); }))
    );
}

game::Status Playback::start() {
    // A retained event from an earlier installation must never enter a later generation.
    auto gate = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit || mState != LifecycleState::Stopped) {
            auto code = !mAbruptExit && (mState == LifecycleState::Running || mState == LifecycleState::Starting)
                            ? game::ErrorCode::Busy : game::ErrorCode::Rejected;
            return game::makeError(code, {}, "Playback.start", "active or stopping");
        }
        mAccepting = gate;
        mState = LifecycleState::Starting;
        mDriving = true;
        mStopStep = 1;
    }

    bool installed = false;
    auto unwind = [&] {
        // An unsuccessful install may mean another host owns this context. Leave its events alone.
        if (!installed) destroyOwners();
        {
            std::lock_guard lock(mMutex);
            mDriving = false;
            if (mAbruptExit) return;
            mState = installed ? LifecycleState::Stopping : LifecycleState::Stopped;
        }
        if (installed) (void)stop();
    };
    game::Status status;
    try {
        mRecorder = std::make_unique<core::recording::Recorder>(mContext);
        mReplayer = std::make_unique<core::replay::Replayer>(mContext);
        mExport = std::make_unique<exporting::ExportSession>(mContext, *mReplayer);
        mEditor = std::make_unique<editor::EditorRuntimeHost>(mContext, *mRecorder, *mReplayer, *mExport);
        {
            std::lock_guard lock(mMutex);
            if (mAbruptExit) {
                mDriving = false;
                return game::makeError(game::ErrorCode::Rejected, {}, "Playback.start", "process exit");
            }
            // Startup broadcasts reach owners before native event admission opens.
            mOwnersAlive = std::make_shared<std::atomic<bool>>(true);
            subscribeEvents();
        }
        game::Events events{
            .tick = [this, gate](auto const& v) { if (*gate) mGameBus.publishTick(v); },
            .update = [this, gate](auto const& v) { if (*gate) mGameBus.publishClientUpdate(v); },
            .packet = [this, gate](auto const& v) { if (*gate) mGameBus.publishPacket(v); },
            .sessionChanged = [this, gate](auto const& v) { if (*gate) mLifecycleBus.publishSessionChanged(v); },
            .capabilitiesChanged = [this, gate](auto const& v) {
                if (!gate->load(std::memory_order_acquire)) return;
                (void)mCapabilityTracker.update(game::client::capabilityBits(mContext));
                if (!gate->load(std::memory_order_acquire)) return;
                mLifecycleBus.publishCapabilitiesChanged(v);
            },
            .dimensionPending = [this, gate](std::int32_t v) { if (*gate) mLifecycleBus.publishDimensionPending(v); },
            .localViewSample = [this, gate](float v) { if (*gate) mGameBus.publishLocalViewSample(v); },
            .memorySound = [this, gate](auto const& v) { if (*gate) mGameBus.publishMemorySound(v); },
        };
        status = game::client::installEvents(mContext, std::move(events));
        installed = game::isOk(status);
        if (installed) {
            mCompatRecorderAdapter->bind(mRecorder.get());
            integration::setCompatRecorderSource(mCompatRecorderAdapter.get());
            (void)mCapabilityTracker.update(game::client::capabilityBits(mContext));
            mLifecycleBus.publishCapabilitiesChanged(game::client::capabilities(mContext));
            mLifecycleBus.publishSessionChanged(game::client::sessionState(mContext));
            status = updateCaptureMode(mRecorder->captureMode());
        }
    } catch (...) {
        unwind();
        throw;
    }
    if (game::isOk(status)) {
        std::lock_guard lock(mMutex);
        if (mState == LifecycleState::Starting) {
            ++mGeneration;
            mDriving = false;
            mState = LifecycleState::Running;
            gate->store(true);
            return status;
        }
        status = game::makeError(game::ErrorCode::Rejected, {}, "Playback.start", "stop requested during startup");
    }
    unwind();
    return status;
}

void Playback::onTick(game::TickSample const& sample) {
    if (!mReplayer->isActive()) {
        mRecorder->onTick(sample);
        return;
    }
    if (!mExport->beforeTick(sample, mReplayer->appliedTick())) return;
    mReplayer->onTick(sample);
    mExport->afterTick(sample, mReplayer->appliedTick());
}

game::Status Playback::updateCaptureMode(game::PacketCaptureMode mode) {
    if (!mCaptureAvailable) mode = game::PacketCaptureMode::Off;
    if (mMode == mode) return game::okStatus();
    auto status = game::client::setPacketCaptureMode(mContext, mode);
    if (game::isOk(status)) mMode = mode;
    return status;
}

void Playback::onClientUpdate(game::ClientUpdateSample const& sample) {
    mEditor->applyCommands();
    mReplayer->onClientUpdate(sample);
    mExport->onClientUpdate(sample);
    mEditor->publish();
    auto status = updateCaptureMode(mReplayer->isActive() ? game::PacketCaptureMode::ReplayRequests
                                                         : mRecorder->captureMode());
    if (auto error = game::errorOf(status)) log::warn(mContext, "Packet capture: {}", error->reason);
}

void Playback::onPacket(game::PacketView const& packet) {
    if (mReplayer->isActive()) mReplayer->onPacket(packet);
    else mRecorder->onPacket(packet);
}
void Playback::onSessionChanged(game::SessionState const& session) {
    mRecorder->onSessionChanged(session);
    mReplayer->onSessionChanged(session);
}
void Playback::onCapabilitiesChanged(game::CapabilitySnapshot const& caps) {
    mFeatureHost.reconcile(mContext, caps);
    mCaptureAvailable = caps.packetCapture.available;
    mEditor->onCapabilitiesChanged(caps);
}

void Playback::draw(game::SurfaceMetrics const& surface, float dtSeconds) {
    {
        std::lock_guard lock(mMutex);
        if (mState != LifecycleState::Running) return;
        ++mDraws;
    }
    struct Draw {
        Playback& host;
        ~Draw() {
            std::lock_guard lock(host.mMutex);
            --host.mDraws;
        }
    } draw{*this};
    mEditor->draw(surface, dtSeconds);
}

bool Playback::requestStop() noexcept {
    std::lock_guard lock(mMutex);
    if (mState == LifecycleState::Stopped) return false;
    mAccepting->store(false);
    if (mState != LifecycleState::StoppingDeferred) mState = LifecycleState::Stopping;
    return true;
}

void Playback::releaseForAbruptExit() noexcept {
    std::lock_guard lock(mMutex);
    mAbruptExit = true;
    mState = LifecycleState::Stopped;
    if (mAccepting) mAccepting->store(false, std::memory_order_release);
    if (mOwnersAlive) mOwnersAlive->store(false, std::memory_order_release);
    mCapabilityTracker.invalidate();
    for (auto& sub : mEventSubscriptions) sub.detach();
    mEventSubscriptions.clear();
    if (integration::compatRecorderSource() == mCompatRecorderAdapter.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
}

game::Status Playback::stop() {
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) return game::makeError(game::ErrorCode::Rejected, {}, "Playback.stop", "process exit");
        if (mState == LifecycleState::Stopped) return game::okStatus();
        mAccepting->store(false);
        mState = LifecycleState::Stopping;
        if (mDriving) return busy("lifecycle transition in progress");
        mDriving = true;
    }
    game::Status status;
    try {
        status = advanceShutdown();
    } catch (...) {
        std::lock_guard lock(mMutex);
        mDriving = false;
        if (!mAbruptExit) mState = LifecycleState::StoppingDeferred;
        throw;
    }
    std::lock_guard lock(mMutex);
    mDriving = false;
    if (mAbruptExit) return game::makeError(game::ErrorCode::Rejected, {}, "Playback.stop", "process exit");
    if (auto error = std::get_if<game::Error>(&status)) {
        if (error->code == game::ErrorCode::WrongThread) error->code = game::ErrorCode::Busy;
        mState = LifecycleState::StoppingDeferred;
    } else {
        mState = LifecycleState::Stopped;
    }
    return status;
}

bool Playback::renderReleaseRequested() const noexcept {
    std::lock_guard lock(mMutex);
    return !mAbruptExit && mRenderRequested && !mRenderRelease;
}
void Playback::renderReleased(game::Status status) {
    std::lock_guard lock(mMutex);
    if (mRenderRequested && !mRenderRelease) mRenderRelease = std::move(status);
}

game::Status Playback::advanceShutdown() {
    // uninstallEvents fences native callbacks, posted tasks and server work. Draws have a separate admission count.
    if (mStopStep == 1) {
        if (auto s = updateCaptureMode(game::PacketCaptureMode::Off); !game::isOk(s)) return s;
        if (auto s = game::client::uninstallEvents(mContext); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 2) {
        {
            std::lock_guard lock(mMutex);
            if (mDraws) return busy("draw in progress");
        }
        mEditor->flushProject();
        ++mStopStep;
    }
    if (mStopStep == 3) {
        if (auto s = mExport->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 4) {
        if (auto s = game::audio::stopCapture(mContext); !game::isOk(s)) return s;
        if (auto s = game::audio::drainReceipts(mContext); !game::isOk(s)) return s;
        if (auto s = game::audio::setMasterGain(mContext, std::nullopt); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 5) {
        if (auto s = mRecorder->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 6) {
        if (auto s = mReplayer->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 7) {
        {
            std::lock_guard lock(mMutex);
            mRenderRequested = true;
            if (!mRenderRelease) return busy("awaiting render owner release");
            if (!game::isOk(*mRenderRelease)) {
                auto status = std::move(*mRenderRelease);
                mRenderRelease.reset();
                return status;
            }
        }
        if (auto s = game::audio::releaseAudioResources(mContext); !game::isOk(s)) return s;
        destroyOwners();
        std::lock_guard lock(mMutex);
        mRenderRequested = false;
        mRenderRelease.reset();
    }
    return game::okStatus();
}
} // namespace playback
