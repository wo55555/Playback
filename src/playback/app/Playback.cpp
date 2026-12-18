#include "playback/app/Playback.h"
#include <atomic>
#include <string>
#include <utility>

namespace playback::app {

namespace {
game::Error failure(game::Context& context, game::ErrorCode code, const char* primitive, std::string reason) {
    return game::makeError(code, game::system::gameVersion(context), primitive, std::move(reason));
}
} // namespace

// Ingress borrows one generation through a weak reference. No installed handler captures the host.
struct Playback::Cycle {
    explicit Cycle(LifecycleCallbacks value) : callbacks(std::move(value)) {}

    LifecycleCallbacks callbacks;
    std::atomic<bool>  accepting{false};

    // Only the current shutdown driver accesses progress. Notifications survive retries.
    std::uint8_t notified{0};
    bool         detached{false};
    bool         inputReleased{false};
    bool         quiesced{false};
    std::uint8_t hooksInvoked{0};
    bool         producersStopped{false};
    bool         verified{false};
    bool         audioReleased{false};
    bool         renderReleased{false};

    void notify(std::uint8_t step, std::string_view name) {
        if (step <= notified) return;
        notified = step;
        if (callbacks.onShutdownStep) callbacks.onShutdownStep(step, name);
    }

    static game::IngressCallbacks wrap(std::weak_ptr<Cycle> weak) {
        auto forward = [weak](auto member) {
            return [weak, member](const auto& event) {
                auto cycle = weak.lock();
                if (!cycle || !cycle->accepting.load()) return;
                const auto& handler = cycle->callbacks.ingress.*member;
                if (handler) handler(event);
            };
        };
        return {
            forward(&game::IngressCallbacks::onClientTick),
            forward(&game::IngressCallbacks::onPacket),
            forward(&game::IngressCallbacks::onSessionChanged),
            forward(&game::IngressCallbacks::onCapabilitiesChanged),
            forward(&game::IngressCallbacks::onClientUpdate),
            forward(&game::IngressCallbacks::onDimensionTransitionPending),
            forward(&game::IngressCallbacks::onLocalViewFrame),
            forward(&game::IngressCallbacks::onMemorySound)
        };
    }
};

Playback::Playback() : Playback(game::activeContext()) {}
Playback::Playback(game::Context& context) : mContext(context) {}

Playback::~Playback() {
    if (mAbruptExit || state() == LifecycleState::Stopped) return;
    try {
        (void)stop();
    } catch (...) {
        // Destruction cannot propagate a shutdown hook failure.
    }
}

void Playback::releaseForAbruptExit() noexcept {
    std::lock_guard lock(mMutex);
    mAbruptExit = true;
    if (mCycle) {
        mCycle->accepting.store(false);
        if (mState != LifecycleState::StoppingDeferred) mState = LifecycleState::Stopping;
    }
}

LifecycleState Playback::state() const noexcept {
    std::lock_guard lock(mMutex);
    return mState;
}

bool Playback::isRunning() const noexcept { return state() == LifecycleState::Running; }

bool Playback::isStopping() const noexcept {
    const auto current = state();
    return current == LifecycleState::Stopping || current == LifecycleState::StoppingDeferred;
}

std::uint64_t Playback::generation() const noexcept {
    std::lock_guard lock(mMutex);
    return mGeneration;
}

game::Status Playback::start(LifecycleCallbacks callbacks) {
    auto cycle = std::make_shared<Cycle>(std::move(callbacks));
    {
        std::unique_lock lock(mMutex);
        if (mAbruptExit || mState != LifecycleState::Stopped) {
            const auto code = !mAbruptExit && (mState == LifecycleState::Starting || mState == LifecycleState::Running)
                                ? game::ErrorCode::Busy
                                : game::ErrorCode::Rejected;
            lock.unlock();
            return failure(mContext, code, "app.playback.start", "host is active or stopping");
        }
        mCycle   = cycle;
        mState   = LifecycleState::Starting;
        mDriving = true;
    }

    game::Status result;
    try {
        result = game::client::probeStartup(mContext);
        if (game::isOk(result)) result = game::client::installIngress(mContext, Cycle::wrap(cycle));
    } catch (...) {
        std::lock_guard lock(mMutex);
        mCycle.reset();
        mState   = LifecycleState::Stopped;
        mDriving = false;
        throw;
    }
    {
        std::lock_guard lock(mMutex);
        if (!game::isOk(result)) {
            mCycle.reset();
            mState   = LifecycleState::Stopped;
            mDriving = false;
            return result;
        }
        if (mState == LifecycleState::Starting) {
            ++mGeneration;
            mState   = LifecycleState::Running;
            mDriving = false;
            cycle->accepting.store(true);
            return game::okStatus();
        }
    }
    // A stop raced installation. Close the newly installed ingress without ever admitting work.
    result = driveShutdown(cycle, true);
    if (!game::isOk(result)) return result;
    return failure(mContext, game::ErrorCode::Rejected, "app.playback.start", "shutdown requested during startup");
}

bool Playback::requestStop() noexcept {
    bool requested = false;
    try {
        (void)shutdown(true, requested);
    } catch (...) {
        // The gate stays closed; stop() can retry unfinished operations on the owner thread.
    }
    return requested;
}

game::Status Playback::stop() {
    bool requested = false;
    return shutdown(false, requested);
}

game::Status Playback::shutdown(bool requestOnly, bool& requested) {
    std::shared_ptr<Cycle> cycle;
    {
        std::unique_lock lock(mMutex);
        if (mState == LifecycleState::Stopped) return game::okStatus();
        requested = true;
        cycle     = mCycle;
        cycle->accepting.store(false);
        if (mState != LifecycleState::StoppingDeferred) mState = LifecycleState::Stopping;
        // Never queue behind a driver that might be waiting for this callback to return.
        if (mDriving) {
            if (requestOnly) return game::okStatus();
            lock.unlock();
            return failure(mContext, game::ErrorCode::Busy, "app.playback.stop", "lifecycle transition in progress");
        }
        mDriving = true;
    }
    return driveShutdown(cycle, requestOnly);
}

game::Status Playback::driveShutdown(const std::shared_ptr<Cycle>& cycle, bool requestOnly) {
    game::Status result;
    try {
        result = advance(*cycle, requestOnly);
    } catch (...) {
        std::lock_guard lock(mMutex);
        mDriving = false;
        throw;
    }
    std::lock_guard lock(mMutex);
    mDriving = false;
    if (!requestOnly && game::isOk(result)) {
        mCycle.reset();
        mState = LifecycleState::Stopped;
    }
    return result;
}

game::Status Playback::advance(Cycle& cycle, bool requestOnly) {
    cycle.notify(1, "mark_stopping");
    cycle.notify(2, "detach_ingress_and_release_input");
    game::Status detach;
    if (!cycle.detached) {
        detach         = game::client::detachIngress(mContext);
        cycle.detached = game::isOk(detach);
    }
    if (!cycle.inputReleased) {
        auto input          = game::view::releaseInputForFocusLoss(mContext);
        cycle.inputReleased = game::isOk(input);
        if (!cycle.inputReleased && cycle.detached) return input;
    }
    if (!cycle.detached || requestOnly) return detach;

    cycle.notify(3, "quiesce_callbacks");
    if (!cycle.quiesced) {
        auto status = game::client::quiesceCallbacks(mContext);
        if (const auto* error = game::errorOf(status)) {
            if (error->code != game::ErrorCode::WrongThread) return status;
            {
                std::lock_guard lock(mMutex);
                mState = LifecycleState::StoppingDeferred;
            }
            return failure(
                mContext,
                game::ErrorCode::Busy,
                "app.playback.quiesce",
                "deferred shutdown from active callback"
            );
        }
        cycle.quiesced = true;
        std::lock_guard lock(mMutex);
        mState = LifecycleState::Stopping;
    }

    // A submission can still be transferring ownership to a queue, including on this stack.
    // Never wait for it here or let the drains race a late submission.
    {
        std::unique_lock lock(mMutex);
        if (mAdmissions != 0) {
            lock.unlock();
            return failure(mContext, game::ErrorCode::Busy, "app.playback.quiesce", "work submission in progress");
        }
    }
    auto invokeOnce = [&cycle](std::uint8_t index, const std::function<void()>& hook) {
        if (index <= cycle.hooksInvoked) return;
        cycle.hooksInvoked = index;
        if (hook) hook();
    };
    cycle.notify(4, "stop_producers");
    if (!cycle.producersStopped) {
        invokeOnce(1, cycle.callbacks.onStopRecording);
        invokeOnce(2, cycle.callbacks.onStopReplay);
        invokeOnce(3, cycle.callbacks.onStopExport);
        if (auto status = game::audio::stopCapture(mContext); !game::isOk(status)) return status;
        if (auto status = game::render::clearExportClockOverride(mContext); !game::isOk(status)) return status;
        cycle.producersStopped = true;
    }

    if (!cycle.verified) {
        cycle.notify(5, "drain_queues_and_settle_receipts");
        if (auto status = game::system::drainTasks(mContext); !game::isOk(status)) return status;
        if (auto status = game::render::drainCaptures(mContext); !game::isOk(status)) return status;
        if (auto status = game::audio::drainReceipts(mContext); !game::isOk(status)) return status;
        if (auto status = game::audio::flushGainRelease(mContext); !game::isOk(status)) return status;

        cycle.notify(6, "join_workers_and_verify_settled");
        invokeOnce(4, cycle.callbacks.onJoinWorkers);
        const auto tasks    = game::system::pendingTaskCount(mContext);
        const auto captures = game::render::pendingCaptureCount(mContext);
        const auto receipts = game::audio::pendingReceiptCount(mContext);
        const bool settled  = isSettled();
        if (tasks || captures || receipts || !settled) {
            return failure(
                mContext,
                game::ErrorCode::Busy,
                "app.playback.settle",
                "pending tasks=" + std::to_string(tasks) + ", captures=" + std::to_string(captures)
                    + ", receipts=" + std::to_string(receipts) + ", settled=" + (settled ? "true" : "false")
            );
        }
        cycle.verified = true;
    }

    cycle.notify(7, "release_resources");
    if (!cycle.audioReleased) {
        if (auto status = game::audio::releaseAudioResources(mContext); !game::isOk(status)) return status;
        cycle.audioReleased = true;
    }
    if (!cycle.renderReleased) {
        if (auto status = game::render::releaseRenderResources(mContext); !game::isOk(status)) return status;
        cycle.renderReleased = true;
    }
    return game::client::releaseResources(mContext);
}

bool                     Playback::isSettled() const { return game::system::isSettled(mContext); }
game::CapabilitySnapshot Playback::capabilities() const { return game::client::capabilitySnapshot(mContext); }
game::SessionState       Playback::sessionState() const { return game::client::sessionState(mContext); }

template <class F>
auto Playback::admit(const char* primitive, F operation) -> decltype(operation()) {
    {
        std::unique_lock lock(mMutex);
        if (mAbruptExit || mState != LifecycleState::Running) {
            lock.unlock();
            return failure(mContext, game::ErrorCode::Rejected, primitive, "host is not running");
        }
        ++mAdmissions;
    }
    struct Admission {
        Playback& host;
        ~Admission() {
            std::lock_guard lock(host.mMutex);
            --host.mAdmissions;
        }
    } admission{*this};
    return operation();
}

game::Status Playback::refreshCapabilities(game::RefreshReason reason) {
    return admit("app.playback.refreshCapabilities", [&] {
        return game::client::refreshCapabilities(mContext, reason);
    });
}

game::Result<game::Ticket> Playback::postWork(
    game::WorldGuard                       guard,
    std::function<void()>                  task,
    std::function<void(game::TaskOutcome)> completion
) {
    return admit("app.playback.postWork", [&] {
        return game::system::postToGameThread(mContext, guard, std::move(task), std::move(completion));
    });
}

game::Status Playback::launchWorld(const game::LaunchWorldRequest& request) {
    return admit("app.playback.launchWorld", [&] { return game::world::launchReplayWorld(mContext, request); });
}

game::Status Playback::leaveWorld(game::WorldGuard guard) {
    return admit("app.playback.leaveWorld", [&] { return game::world::leaveReplayWorld(mContext, guard); });
}

game::Status Playback::setInputAuthority(const game::InputAuthorityState& input) {
    return admit("app.playback.setInputAuthority", [&] { return game::view::setInputAuthority(mContext, input); });
}

game::Result<game::Ticket> Playback::requestFrameCapture(
    game::FrameCaptureRequest                      request,
    std::function<void(game::FrameCaptureReceipt)> completion
) {
    return admit("app.playback.requestFrameCapture", [&] {
        return game::render::requestFrameCapture(mContext, request, std::move(completion));
    });
}

game::Result<game::Ticket> Playback::startAudioCapture(
    std::function<void(game::AudioChunk)>   onChunk,
    std::function<void(game::AudioReceipt)> completion
) {
    return admit("app.playback.startAudioCapture", [&] {
        return game::audio::startCapture(mContext, std::move(onChunk), std::move(completion));
    });
}

} // namespace playback::app
