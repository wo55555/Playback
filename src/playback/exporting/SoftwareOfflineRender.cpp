#include "SoftwareOfflineRender.h"

#include "OfflineRenderBoundary.h"

#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::exporting {

namespace {

[[nodiscard]] bool clockAvailable(SoftwareOfflineRenderSources const& sources) {
    if (!sources.presentedFrameCount) return false;
    if (sources.timingMode == SoftwareOfflineRenderTimingMode::SoftwareCounters) return true;
    // Acquisition checks installation even after a successful hook request.
    if (!sources.isOfflineRenderClockInstalled) return false;
    if (sources.isOfflineRenderClockAvailable) {
        if (!sources.isOfflineRenderClockAvailable()) return false;
        if (sources.hookOfflineRenderClock) return true;
    }
    return sources.isOfflineRenderClockInstalled();
}

[[nodiscard]] bool clockReady(SoftwareOfflineRenderSources const& sources) {
    return sources.presentedFrameCount
        && (sources.timingMode == SoftwareOfflineRenderTimingMode::SoftwareCounters
            || (sources.isOfflineRenderClockInstalled && sources.isOfflineRenderClockInstalled()));
}

} // namespace

class SoftwareOfflineRenderState {
public:
    explicit SoftwareOfflineRenderState(SoftwareOfflineRenderSources sources) : mSources(std::move(sources)) {}

    ~SoftwareOfflineRenderState() {
        keyframe::CameraTimelineRenderContextHandle cameraContext;
        bool                                        hadPublished = false;
        {
            std::scoped_lock lock(mMutex);
            if (mClockPublished) {
                hadPublished    = true;
                mClockPublished = false;
                mClockToken     = 0;
                cameraContext   = std::move(mCameraContext);
            }
        }
        if (cameraContext) {
            keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cameraContext);
        }
        if (hadPublished && mSources.finishRenderTime) {
            mSources.finishRenderTime();
        }
    }

    [[nodiscard]] OfflineRenderClockPublishResult
    publish(OfflineRenderClockSample sample, OfflineRenderClockToken& token) {
        token = {};
        if (!clockReady(mSources)) return OfflineRenderClockPublishResult::Unavailable;
        if (!sample.replayTime.isValid() || !sample.clientTime.isValid()) {
            return OfflineRenderClockPublishResult::InvalidSample;
        }

        uint64_t id = 0;
        {
            std::scoped_lock lock(mMutex);
            if (mClockPublished) return OfflineRenderClockPublishResult::Busy;

            id = mNextClockId++;
            if (mNextClockId == 0) ++mNextClockId;
            mClockPublished     = true;
            mClockToken         = id;
            mPresentedAtPublish = mSources.presentedFrameCount();
            token.id            = id;
        }

        auto cameraSample  = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, sample.replayTime);
        auto cameraContext = keyframe::publishCameraTimelineRenderContext(
            keyframe::CameraTimelineRenderContext{
                sample.replayTime,
                keyframe::CameraTimelineSource::Export,
                id,
                cameraSample,
                {},
                sample.frameIndex,
            }
        );

        bool stored = false;
        {
            std::scoped_lock lock(mMutex);
            if (mClockPublished && mClockToken == id) {
                mCameraContext = cameraContext;
                stored         = true;
            }
        }
        if (!stored) {
            keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cameraContext);
            return OfflineRenderClockPublishResult::Published;
        }

        auto const policy = cameraSample ? core::replay::evaluateCameraModeSubjectPolicy(cameraSample->mode)
                                         : core::replay::CameraSubjectPolicy{};
        if (mSources.setSubjectHidden) mSources.setSubjectHidden(policy.hideSubject);
        if (mSources.setSubjectThirdPerson) mSources.setSubjectThirdPerson(policy.thirdPerson);
        if (mSources.advanceRenderTime) mSources.advanceRenderTime(sample.kind, sample.deltaTicks, true);
        return OfflineRenderClockPublishResult::Published;
    }

    void clear(OfflineRenderClockToken token) {
        keyframe::CameraTimelineRenderContextHandle cameraContext;
        {
            std::scoped_lock lock(mMutex);
            if (!mClockPublished || mClockToken != token.id) return;
            mClockPublished = false;
            mClockToken     = 0;
            cameraContext   = std::move(mCameraContext);
        }
        if (cameraContext) {
            keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cameraContext);
        }
        if (mSources.finishRenderTime) mSources.finishRenderTime();
    }

    // A presented frame is the only signal that the published sample was drawn. The count is sampled at publish, so
    // the frame that was already in flight does not count.
    [[nodiscard]] bool applied(OfflineRenderClockToken token) const {
        std::scoped_lock lock(mMutex);
        if (!token || !mClockPublished || mClockToken != token.id || !mSources.presentedFrameCount) return false;
        return mSources.presentedFrameCount() > mPresentedAtPublish;
    }

    [[nodiscard]] bool beginTickGate() {
        if (mSources.beginTickGate && mSources.beginTickGate()) {
            std::scoped_lock lock(mMutex);
            mUsingNativeTickGate = true;
            mTickGateActive      = true;
            mTickPending         = false;
            mTickCompleted       = false;
            mTickCompletion.reset();
            return true;
        }
        if (mSources.timingMode != SoftwareOfflineRenderTimingMode::SoftwareCounters || !mSources.clientUpdateCount) {
            return false;
        }
        std::scoped_lock lock(mMutex);
        if (mTickGateActive) return false;
        mUsingNativeTickGate = false;
        mTickGateActive      = true;
        mTickPending         = false;
        mTickCompleted       = false;
        mTickCompletion.reset();
        return true;
    }

    void endTickGate() {
        bool useNative = false;
        {
            std::scoped_lock lock(mMutex);
            useNative            = mUsingNativeTickGate;
            mUsingNativeTickGate = false;
            mTickGateActive      = false;
            mTickPending         = false;
            mTickCompleted       = false;
            mTickCompletion.reset();
        }
        if (useNative && mSources.endTickGate) mSources.endTickGate();
    }

    [[nodiscard]] runtime::OfflineReplayTickRequestResult requestTick(runtime::OfflineReplayTickToken& token) {
        token = {};
        bool useNative = false;
        {
            std::scoped_lock lock(mMutex);
            if (!mTickGateActive) return runtime::OfflineReplayTickRequestResult::Unavailable;
            useNative = mUsingNativeTickGate;
        }
        if (useNative) {
            return mSources.requestTick ? mSources.requestTick(token)
                                        : runtime::OfflineReplayTickRequestResult::Unavailable;
        }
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
        bool useNative = false;
        {
            std::scoped_lock lock(mMutex);
            useNative = mUsingNativeTickGate;
        }
        if (useNative) {
            return mSources.wasTickCompleted && mSources.wasTickCompleted(token);
        }
        std::scoped_lock lock(mMutex);
        if (!token || !mTickGateActive || mTickToken != token.id) return false;
        observeTickLocked();
        return mTickCompleted;
    }

    [[nodiscard]] std::optional<runtime::OfflineReplayTickCompletion>
    tickCompletion(runtime::OfflineReplayTickToken token) {
        bool useNative = false;
        {
            std::scoped_lock lock(mMutex);
            useNative = mUsingNativeTickGate;
        }
        if (useNative) {
            return mSources.tickCompletion ? mSources.tickCompletion(token) : std::nullopt;
        }
        std::scoped_lock lock(mMutex);
        if (!token || !mTickGateActive || mTickToken != token.id) return std::nullopt;
        observeTickLocked();
        if (!mTickCompletion || mTickCompletion->token != token.id) return std::nullopt;
        return mTickCompletion;
    }

    void onExecutorOpen() {
        if (mSources.beginRenderTime) mSources.beginRenderTime();
    }

    void onExecutorClose() {
        if (mSources.endRenderTime) mSources.endRenderTime();
    }

    [[nodiscard]] bool hasRenderSizeHook() const noexcept { return static_cast<bool>(mSources.configureRenderSize); }

    [[nodiscard]] bool configureRenderSize(uint32_t width, uint32_t height) {
        return mSources.configureRenderSize ? mSources.configureRenderSize(width, height) : false;
    }

    void restoreRenderSize() {
        if (mSources.restoreRenderSize) mSources.restoreRenderSize();
    }

    [[nodiscard]] SoftwareOfflineRenderSources const& sources() const noexcept { return mSources; }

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
    keyframe::CameraTimelineRenderContextHandle         mCameraContext;
    bool                                                mUsingNativeTickGate{};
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

    ~SoftwareFrameExecutor() override { close(); }

    [[nodiscard]] bool open(
        ExportSettings const& settings,
        state::editing::model::EditorStateExt const&,
        std::optional<std::string>
    ) override {
        close();
        uint32_t const ssaa = std::max<uint32_t>(settings.ssaa, 1u);
        if (settings.resolutionX > 0 && settings.resolutionY > 0) {
            uint64_t const renderW = static_cast<uint64_t>(settings.resolutionX) * ssaa;
            uint64_t const renderH = static_cast<uint64_t>(settings.resolutionY) * ssaa;
            if (renderW > MaxExportResolution || renderH > MaxExportResolution
                || renderW > static_cast<uint64_t>(std::numeric_limits<int>::max())
                || renderH > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                mMessage = "Export render resolution exceeds supported limits";
                return false;
            }
            if (mState && mState->hasRenderSizeHook()) {
                if (!mState->configureRenderSize(static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH))) {
                    mMessage = "Failed to configure export render resolution";
                    return false;
                }
                mRenderSizeChanged = true;
            }
            mRenderWidth  = static_cast<uint32_t>(renderW);
            mRenderHeight = static_cast<uint32_t>(renderH);
        } else {
            mRenderWidth  = 0;
            mRenderHeight = 0;
        }
        mExtraRenders = settings.extraRenders;
        mOpen         = true;
        if (mState) mState->onExecutorOpen();
        return true;
    }

    void close() override {
        bool const wasOpen = mOpen;
        mOpen              = false;
        mExtraRenders      = 0;
        mPendingTicket.reset();
        mMessage.clear();
        if (mRenderSizeChanged && mState) mState->restoreRenderSize();
        mRenderSizeChanged = false;
        mRenderWidth       = 0;
        mRenderHeight      = 0;
        if (wasOpen && mState) mState->onExecutorClose();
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
    void pollCapture() override {
        if (auto* cap = mState ? mState->capture() : nullptr) cap->pollFrameCapture();
    }
    [[nodiscard]] uint32_t extraRenders() const override { return mExtraRenders; }

    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override {
        return {mOpen, mRenderSizeChanged, mOpen, mRenderWidth, mRenderHeight, mMessage};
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
    uint32_t                                    mExtraRenders{};
    bool                                        mOpen{};
    bool                                        mRenderSizeChanged{};
    std::string                                 mMessage;
};

std::shared_ptr<SoftwareOfflineRenderState> makeSoftwareOfflineRenderState(SoftwareOfflineRenderSources sources) {
    return std::make_shared<SoftwareOfflineRenderState>(std::move(sources));
}

OfflineRenderPlatformPort
makeSoftwareOfflineRenderPlatformPort(std::shared_ptr<SoftwareOfflineRenderState> const& state) {
    auto const held = state ? state : std::make_shared<SoftwareOfflineRenderState>(SoftwareOfflineRenderSources{});
    OfflineRenderPlatformPort port;
    port.isClockInstalled   = [held] { return clockReady(held->sources()); };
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
    auto const& sources   = held->sources();
    if (sources.rendererCamera) port.rendererCamera = sources.rendererCamera;
    if (sources.pushEntityVisibility) port.pushEntityVisibility = sources.pushEntityVisibility;
    if (sources.setSolidSky) port.setSolidSky = sources.setSolidSky;
    if (sources.skyBeforeForce) port.skyBeforeForce = sources.skyBeforeForce;
    port.capture = held->capture();
    port.now     = [held] { return held->now(); };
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
    port.hookOfflineRenderClock = [hook = sources.hookOfflineRenderClock, mode = sources.timingMode](bool enable) {
        return hook ? hook(enable) : mode == SoftwareOfflineRenderTimingMode::SoftwareCounters;
    };
    port.isOfflineRenderClockInstalled = [sources] { return clockReady(sources); };
    port.isOfflineRenderClockAvailable = [sources] { return clockAvailable(sources); };
    port.setExportThrottlingDisabled   = sources.setExportThrottlingDisabled;
    if (sources.takeTickPacing) port.takeOfflineReplayTickPacing = sources.takeTickPacing;
    port.mixExternalAudioForExport = [](CompiledExportPlan const&                             plan,
                                        std::vector<state::editing::model::AudioTrack> const& tracks,
                                        std::filesystem::path const&                          gameAudioSidecarWav,
                                        std::filesystem::path const&                          outputWavPath) {
        return audio::external::mixExternalAudioForExport(plan, tracks, gameAudioSidecarWav, outputWavPath);
    };
    port.muxAudioIntoVideo = [](std::filesystem::path const& videoPath,
                                std::filesystem::path const& sidecarWav,
                                ExportContainer              container,
                                AudioCodec                   codec,
                                uint32_t                     bitrateKbps) {
        return audio::exportmux::muxAudioIntoVideo(videoPath, sidecarWav, container, codec, bitrateKbps);
    };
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
