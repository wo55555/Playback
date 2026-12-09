#include "SoftwareOfflineRender.h"

#include "OfflineRenderBoundary.h"

#include <mutex>
#include <optional>
#include <utility>

namespace playback::exporting {

namespace {

// The Windows gate returns false from begin until its hooks are installed, and Unavailable from a request while the
// gate is down. A missing counter is the software equivalent of those hooks not being installed.
[[nodiscard]] bool bound(std::function<uint64_t()> const& counter) { return static_cast<bool>(counter); }

} // namespace

class SoftwareOfflineRenderState {
public:
    explicit SoftwareOfflineRenderState(SoftwareOfflineRenderSources sources) : mSources(std::move(sources)) {}

    [[nodiscard]] bool clockInstalled() const { return bound(mSources.presentedFrameCount); }

    [[nodiscard]] OfflineRenderClockPublishResult
    publish(OfflineRenderClockSample sample, OfflineRenderClockToken& token) {
        token = {};
        if (!clockInstalled()) return OfflineRenderClockPublishResult::Unavailable;
        if (!sample.replayTime.isValid() || !sample.clientTime.isValid()) {
            return OfflineRenderClockPublishResult::InvalidSample;
        }

        std::scoped_lock lock(mMutex);
        if (mClockPublished) return OfflineRenderClockPublishResult::Busy;

        uint64_t id = mNextClockId++;
        if (mNextClockId == 0) ++mNextClockId;
        mClockPublished     = true;
        mClockToken         = id;
        mPresentedAtPublish = mSources.presentedFrameCount();
        token.id            = id;
        return OfflineRenderClockPublishResult::Published;
    }

    void clear(OfflineRenderClockToken token) {
        std::scoped_lock lock(mMutex);
        if (!mClockPublished || mClockToken != token.id) return;
        mClockPublished = false;
        mClockToken     = 0;
    }

    // A presented frame is the only signal that the published sample was drawn. The count is sampled at publish, so
    // the frame that was already in flight does not count.
    [[nodiscard]] bool applied(OfflineRenderClockToken token) const {
        std::scoped_lock lock(mMutex);
        if (!token || !mClockPublished || mClockToken != token.id || !mSources.presentedFrameCount) return false;
        return mSources.presentedFrameCount() > mPresentedAtPublish;
    }

    [[nodiscard]] bool beginTickGate() {
        if (!bound(mSources.clientUpdateCount)) return false;
        std::scoped_lock lock(mMutex);
        if (mTickGateActive) return false;
        mTickGateActive = true;
        mTickPending    = false;
        mTickCompleted  = false;
        mTickCompletion.reset();
        return true;
    }

    void endTickGate() {
        std::scoped_lock lock(mMutex);
        mTickGateActive = false;
        mTickPending    = false;
        mTickCompleted  = false;
        mTickCompletion.reset();
    }

    [[nodiscard]] runtime::OfflineReplayTickRequestResult requestTick(runtime::OfflineReplayTickToken& token) {
        token = {};
        if (!bound(mSources.clientUpdateCount)) return runtime::OfflineReplayTickRequestResult::Unavailable;

        std::scoped_lock lock(mMutex);
        if (!mTickGateActive) return runtime::OfflineReplayTickRequestResult::Unavailable;
        if (mTickPending) return runtime::OfflineReplayTickRequestResult::Busy;

        uint64_t id = mNextTickId++;
        if (mNextTickId == 0) ++mNextTickId;
        mTickPending      = true;
        mTickCompleted    = false;
        mTickToken        = id;
        mUpdatesAtRequest = mSources.clientUpdateCount();
        // The Windows level-tick hook reads the applied replay tick before it runs the client tick.
        mTickBefore = mSources.sessionTick ? mSources.sessionTick() : 0;
        mTickCompletion.reset();
        token.id = id;
        return runtime::OfflineReplayTickRequestResult::Requested;
    }

    // Completing is observed here, matching the Windows gate where the client update hook writes the completion before
    // wasTickCompleted can see it.
    [[nodiscard]] bool tickCompleted(runtime::OfflineReplayTickToken token) {
        std::scoped_lock lock(mMutex);
        if (!token || !mTickGateActive || mTickToken != token.id) return false;
        observeTickLocked();
        return mTickCompleted;
    }

    [[nodiscard]] std::optional<runtime::OfflineReplayTickCompletion>
    tickCompletion(runtime::OfflineReplayTickToken token) {
        std::scoped_lock lock(mMutex);
        if (!token || !mTickGateActive || mTickToken != token.id) return std::nullopt;
        observeTickLocked();
        if (!mTickCompletion || mTickCompletion->token != token.id) return std::nullopt;
        return mTickCompletion;
    }

    [[nodiscard]] visuals::IExportFrameCapture* capture() const noexcept { return mSources.capture; }

    [[nodiscard]] std::chrono::steady_clock::time_point now() const {
        return mSources.now ? mSources.now() : std::chrono::steady_clock::now();
    }

private:
    // One client update completes the armed request. The Windows gate reads the applied replay tick before the
    // client tick and again after it, and the boundary treats replayTickAfter reaching the frame's tick as the
    // initialization handshake. A null sessionTick reports 0, the same as a tick that did not move.
    void observeTickLocked() {
        if (!mTickPending || mTickCompleted || !mSources.clientUpdateCount) return;
        if (mSources.clientUpdateCount() <= mUpdatesAtRequest) return;

        int const after = mSources.sessionTick ? mSources.sessionTick() : 0;
        mTickPending    = false;
        mTickCompleted  = true;
        mTickCompletion = runtime::OfflineReplayTickCompletion{mTickToken, mTickBefore, after, true};
    }

    SoftwareOfflineRenderSources                        mSources;
    mutable std::mutex                                  mMutex;
    uint64_t                                            mNextClockId{1};
    bool                                                mClockPublished{};
    uint64_t                                            mClockToken{};
    uint64_t                                            mPresentedAtPublish{};
    bool                                                mTickGateActive{};
    bool                                                mTickPending{};
    bool                                                mTickCompleted{};
    uint64_t                                            mNextTickId{1};
    uint64_t                                            mTickToken{};
    uint64_t                                            mUpdatesAtRequest{};
    int                                                 mTickBefore{};
    std::optional<runtime::OfflineReplayTickCompletion> mTickCompletion;
};

class SoftwareFrameExecutor final : public IOfflineRenderFrameExecutor {
public:
    explicit SoftwareFrameExecutor(std::shared_ptr<SoftwareOfflineRenderState> state) : mState(std::move(state)) {}

    [[nodiscard]] bool open(
        ExportSettings const& settings,
        state::editing::model::EditorStateExt const&,
        std::optional<std::string>
    ) override {
        close();
        mRenderWidth  = settings.resolutionX;
        mRenderHeight = settings.resolutionY;
        mOpen         = true;
        return true;
    }

    void close() override {
        mOpen = false;
        mPendingTicket.reset();
        mMessage.clear();
    }

    [[nodiscard]] OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const& frame, OfflineRenderClockToken clockToken) override {
        if (!mOpen || !clockToken || !mState) {
            mMessage = "The software frame executor is not ready";
            return OfflineRenderFrameExecutionResult::Failed;
        }
        if (mPendingTicket && !sameTicket(*mPendingTicket, frame.ticket)) {
            mMessage = "The software frame executor received a second sample before the first completed";
            return OfflineRenderFrameExecutionResult::Failed;
        }
        if (!mPendingTicket) mPendingTicket = frame.ticket;
        // The boundary treats Waiting as "the clock is not applied yet" and Executed as the sample landing.
        if (!mState->applied(clockToken)) return OfflineRenderFrameExecutionResult::Waiting;
        return OfflineRenderFrameExecutionResult::Executed;
    }

    [[nodiscard]] OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken clockToken) override {
        if (!mOpen || !clockToken || mPendingTicket || !mState) {
            mMessage = "The software frame executor cannot render a warm-up frame in its current state";
            return OfflineRenderFrameExecutionResult::Failed;
        }
        if (!mState->applied(clockToken)) return OfflineRenderFrameExecutionResult::Waiting;
        return OfflineRenderFrameExecutionResult::Executed;
    }

    void completeWarmup() override {}
    void completeSample(visuals::FrameTicket const& ticket) override {
        if (!mPendingTicket || !sameTicket(*mPendingTicket, ticket)) return;
        mPendingTicket.reset();
    }
    void                   pollCapture() override {}
    [[nodiscard]] uint32_t extraRenders() const override { return 0; }

    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override {
        return {mOpen, false, mOpen, mRenderWidth, mRenderHeight, mMessage};
    }
    [[nodiscard]] bool isUiStable() const override { return mOpen; }
    bool               forceFinishDimensionLoading() const override { return false; }

private:
    [[nodiscard]] static bool sameTicket(visuals::FrameTicket const& left, visuals::FrameTicket const& right) {
        return left.frameIndex == right.frameIndex && left.ptsNumerator == right.ptsNumerator
            && left.ptsDenominator == right.ptsDenominator;
    }

    std::shared_ptr<SoftwareOfflineRenderState> mState;
    std::optional<visuals::FrameTicket>         mPendingTicket;
    uint32_t                                    mRenderWidth{};
    uint32_t                                    mRenderHeight{};
    bool                                        mOpen{};
    std::string                                 mMessage;
};

std::shared_ptr<SoftwareOfflineRenderState> makeSoftwareOfflineRenderState(SoftwareOfflineRenderSources sources) {
    return std::make_shared<SoftwareOfflineRenderState>(std::move(sources));
}

OfflineRenderPlatformPort
makeSoftwareOfflineRenderPlatformPort(std::shared_ptr<SoftwareOfflineRenderState> const& state) {
    auto const held = state ? state : std::make_shared<SoftwareOfflineRenderState>(SoftwareOfflineRenderSources{});
    OfflineRenderPlatformPort port;
    port.isClockInstalled   = [held] { return held->clockInstalled(); };
    port.publishClockSample = [held](OfflineRenderClockSample sample, OfflineRenderClockToken& token) {
        return held->publish(std::move(sample), token);
    };
    port.clearClockSample = [held](OfflineRenderClockToken token) { held->clear(token); };
    port.wasSampleApplied = [held](OfflineRenderClockToken token) { return held->applied(token); };
    port.beginTickGate    = [held] { return held->beginTickGate(); };
    port.endTickGate      = [held] { held->endTickGate(); };
    port.requestTick      = [held](runtime::OfflineReplayTickToken& token) { return held->requestTick(token); };
    port.wasTickCompleted = [held](runtime::OfflineReplayTickToken token) { return held->tickCompleted(token); };
    port.tickCompletion   = [held](runtime::OfflineReplayTickToken token) { return held->tickCompletion(token); };
    port.capture          = held->capture();
    port.now              = [held] { return held->now(); };
    // markCaptureArmed, retryMissedScene, rendererCamera, pushEntityVisibility and skyBeforeForce stay unbound.
    // OfflineRenderBoundary calls each of them only after a null check.
    return port;
}

std::unique_ptr<IOfflineRenderFrameExecutor>
makeSoftwareFrameExecutor(std::shared_ptr<SoftwareOfflineRenderState> const& state) {
    auto const held = state ? state : std::make_shared<SoftwareOfflineRenderState>(SoftwareOfflineRenderSources{});
    return std::make_unique<SoftwareFrameExecutor>(held);
}

ExportDriverPlatformPort makeSoftwareExportDriverPlatformPort(SoftwareOfflineRenderSources sources) {
    ExportDriverPlatformPort port;
    port.isIdleDetectionGuardInstalled = [] { return true; };
    port.hookOfflineRenderClock        = [](bool) { return true; };
    port.isOfflineRenderClockInstalled = [sources] { return bound(sources.presentedFrameCount); };
    port.makeRenderBoundary            = [sources](ports::IReplaySession& replay) {
        // The Windows gate reads ReplaySession::getAppliedReplayTick itself. This seam cannot, so the session the
        // boundary is built for supplies it unless the caller already bound one.
        auto wired = sources;
        if (!wired.sessionTick) wired.sessionTick = [&replay] { return replay.getAppliedReplayTick(); };
        auto const state = makeSoftwareOfflineRenderState(std::move(wired));
        return std::make_unique<OfflineRenderBoundary>(
            replay,
            makeSoftwareOfflineRenderPlatformPort(state),
            makeSoftwareFrameExecutor(state)
        );
    };
    return port;
}

} // namespace playback::exporting
