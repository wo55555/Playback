#pragma once

#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/exporting/OfflineRenderRetryPolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::exporting {

struct ActiveClockSample {
    OfflineRenderClockToken                     token;
    OfflineRenderClockSample                    sample;
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    std::chrono::steady_clock::time_point       publishedAt;
    std::chrono::steady_clock::time_point       renderReturnedAt;
    std::chrono::steady_clock::time_point       sceneRetryStartedAt;
    uint64_t                                    captureGeneration{};
    uint64_t                                    renderSerial{};
    uint64_t                                    rendersStarted{};
    uint64_t                                    gameRenderOrdinal{};
    uint32_t                                    sceneRetries{};
    bool                                        captureArmed{};
    bool                                        claimed{};
    bool                                        renderReady{};
    bool                                        cameraRequired{};
    bool                                        entityApplied{};
    bool                                        renderReturned{};
    bool                                        cameraApplicationFailureLogged{};
};

struct AcquiredClockSample {
    OfflineRenderClockToken                     token;
    OfflineRenderClockSample                    sample;
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    uint64_t                                    renderSerial{};
    bool                                        firstRender{};
};

struct OfflineRenderClockClearResult {
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    uint64_t                                    captureGeneration{};
    bool                                        existed{};
};

struct OfflineRenderClockPublishSetup {
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    uint64_t                                    captureGeneration{};
};

struct OfflineRenderSceneRetryProbe {
    bool     pending{false};
    bool     early{false};
    uint32_t overlaysAfterPermit{0};
};

struct OfflineRenderClockRetryDecision {
    OfflineRenderRetryDecision retry;
    uint64_t                   newCaptureGeneration{};
    uint64_t                   frameIndex{};
    uint32_t                   overlaysAfterPermit{};
};

class OfflineRenderClockState {
public:
    [[nodiscard]] OfflineRenderClockPublishResult publish(
        OfflineRenderClockSample const&             sample,
        keyframe::CameraTimelineRenderContextHandle cameraContext,
        uint64_t                                    captureGeneration,
        bool                                        cameraRequired,
        std::chrono::steady_clock::time_point       now,
        OfflineRenderClockToken&                    outToken
    ) {
        return publishWithSetup(
            sample,
            cameraRequired,
            now,
            outToken,
            [] { return true; },
            [&cameraContext, captureGeneration](OfflineRenderClockToken) {
                return OfflineRenderClockPublishSetup{
                    .cameraContext     = std::move(cameraContext),
                    .captureGeneration = captureGeneration,
                };
            }
        );
    }

    template <typename CanPublishFn, typename SetupFn>
    [[nodiscard]] OfflineRenderClockPublishResult publishWithSetup(
        OfflineRenderClockSample const&       sample,
        bool                                  cameraRequired,
        std::chrono::steady_clock::time_point now,
        OfflineRenderClockToken&              outToken,
        CanPublishFn&&                        canPublishFn,
        SetupFn&&                             setupFn
    ) {
        outToken = {};
        std::scoped_lock lock(mMutex);
        if (!canPublishFn()) return OfflineRenderClockPublishResult::Unavailable;
        if (mActiveSample) return OfflineRenderClockPublishResult::Busy;

        outToken.id = allocateTokenIdLocked();
        auto setup  = setupFn(outToken);

        ActiveClockSample active{};
        active.token             = outToken;
        active.sample            = sample;
        active.cameraContext     = std::move(setup.cameraContext);
        active.publishedAt       = now;
        active.captureGeneration = setup.captureGeneration;
        active.cameraRequired    = cameraRequired;
        mActiveSample            = std::move(active);
        return OfflineRenderClockPublishResult::Published;
    }

    bool markCaptureArmed(OfflineRenderClockToken token) {
        if (!token) return false;
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id || mActiveSample->captureGeneration == 0) {
            return false;
        }
        mActiveSample->captureArmed = true;
        return true;
    }

    [[nodiscard]] std::optional<AcquiredClockSample> acquireForRender() {
        std::scoped_lock lock(mMutex);
        if (!mActiveSample) return std::nullopt;
        if (mActiveSample->captureGeneration != 0 && !mActiveSample->captureArmed) return std::nullopt;
        // A capture-carrying sample renders once because that render is captured; one without a capture repeats until
        // released.
        if (mActiveSample->captureGeneration != 0 && mActiveSample->claimed && mActiveSample->renderReturned) {
            return std::nullopt;
        }

        bool const firstRender                        = mActiveSample->rendersStarted++ == 0;
        mActiveSample->claimed                        = true;
        mActiveSample->renderSerial                   = allocateRenderSerialLocked();
        mActiveSample->gameRenderOrdinal              = 0;
        mActiveSample->renderReady                    = false;
        mActiveSample->entityApplied                  = false;
        mActiveSample->renderReturned                 = false;
        mActiveSample->cameraApplicationFailureLogged = false;

        AcquiredClockSample acquired{
            mActiveSample->token,
            mActiveSample->sample,
            mActiveSample->cameraContext,
            mActiveSample->renderSerial,
            firstRender,
        };
        if (!firstRender) {
            acquired.sample.deltaTicks = 0.0f;
            acquired.sample.wholeTicks = 0;
        }
        mLastRenderedSample = acquired;
        return acquired;
    }

    // The last render again, at the same instant. It carries no serial, so nothing takes it for a render of the step
    // that is published now.
    [[nodiscard]] std::optional<AcquiredClockSample> acquireRedrawOfLastRender() {
        std::scoped_lock lock(mMutex);
        if (!mLastRenderedSample) return std::nullopt;
        auto redraw              = *mLastRenderedSample;
        redraw.sample.kind       = OfflineRenderClockKind::KeepAlive;
        redraw.sample.deltaTicks = 0.0f;
        redraw.sample.wholeTicks = 0;
        redraw.renderSerial      = 0;
        redraw.firstRender       = false;
        return redraw;
    }

    void forgetLastRender() {
        std::scoped_lock lock(mMutex);
        mLastRenderedSample.reset();
    }

    bool recordGameRenderStart(OfflineRenderClockToken token, uint64_t renderSerial, uint64_t gameRenderOrdinal) {
        if (!token) return false;
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id || mActiveSample->renderSerial != renderSerial) {
            return false;
        }
        mActiveSample->gameRenderOrdinal = gameRenderOrdinal;
        return true;
    }

    bool markRenderReady(OfflineRenderClockToken token, uint64_t renderSerial, bool ready) {
        if (!token) return false;
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id || mActiveSample->renderSerial != renderSerial) {
            return false;
        }
        mActiveSample->renderReady = ready;
        return true;
    }

    [[nodiscard]] std::optional<uint64_t> completeRender(
        OfflineRenderClockToken               token,
        uint64_t                              renderSerial,
        bool                                  entityApplied,
        std::chrono::steady_clock::time_point now
    ) {
        if (!token) return std::nullopt;
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id || mActiveSample->renderSerial != renderSerial) {
            return std::nullopt;
        }
        mActiveSample->entityApplied    = entityApplied;
        mActiveSample->renderReturned   = true;
        mActiveSample->renderReturnedAt = now;
        if (mActiveSample->captureGeneration != 0) {
            return mActiveSample->captureGeneration;
        }
        return std::nullopt;
    }

    template <typename ProbeFn, typename NextGenFn>
    [[nodiscard]] OfflineRenderClockRetryDecision evaluateAndBeginRetryWithProbe(
        OfflineRenderClockToken               token,
        std::chrono::steady_clock::time_point now,
        ProbeFn&&                             probeFn,
        NextGenFn&&                           nextGenFn
    ) {
        if (!token) return {};
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id) return {};
        auto& active = *mActiveSample;
        if (active.captureGeneration == 0 || !active.captureArmed || !active.renderReturned) {
            return {};
        }
        auto const probe = probeFn(active.captureGeneration);
        if (!probe.pending) return {};

        auto const decision = mRetryPolicy.evaluateAndRecordRetry(
            now,
            active.renderReturnedAt,
            active.sceneRetryStartedAt,
            active.sceneRetries,
            probe.early,
            probe.overlaysAfterPermit
        );
        if (!decision.shouldRetry) return {};

        active.captureGeneration = nextGenFn();
        active.claimed           = false;
        active.renderReady       = false;
        active.entityApplied     = false;
        active.renderReturned    = false;
        if (active.cameraContext && active.cameraContext->appliedFlag) {
            active.cameraContext->appliedFlag->store(false, std::memory_order_release);
        }
        return OfflineRenderClockRetryDecision{
            .retry                = decision,
            .newCaptureGeneration = active.captureGeneration,
            .frameIndex           = active.sample.frameIndex,
            .overlaysAfterPermit  = probe.overlaysAfterPermit,
        };
    }

    template <typename NextGenFn>
    [[nodiscard]] OfflineRenderClockRetryDecision evaluateAndBeginRetry(
        OfflineRenderClockToken               token,
        std::chrono::steady_clock::time_point now,
        bool                                  pendingCapture,
        bool                                  early,
        uint32_t                              overlaysAfterPermit,
        NextGenFn&&                           nextGenFn
    ) {
        return evaluateAndBeginRetryWithProbe(
            token,
            now,
            [pendingCapture, early, overlaysAfterPermit](uint64_t) {
                return OfflineRenderSceneRetryProbe{
                    .pending             = pendingCapture,
                    .early               = early,
                    .overlaysAfterPermit = overlaysAfterPermit,
                };
            },
            std::forward<NextGenFn>(nextGenFn)
        );
    }

    [[nodiscard]] bool
    checkApplied(OfflineRenderClockToken token, bool& outShouldLogCameraFailure, uint64_t& outFrameIndex) {
        outShouldLogCameraFailure = false;
        outFrameIndex             = 0;
        if (!token) return false;
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id || !mActiveSample->renderReady
            || !mActiveSample->renderReturned) {
            return false;
        }
        if (!mActiveSample->cameraRequired) return true;
        auto const& cameraContext = mActiveSample->cameraContext;
        bool const  applied =
            cameraContext && cameraContext->appliedFlag && cameraContext->appliedFlag->load(std::memory_order_acquire);
        if (!applied && !mActiveSample->cameraApplicationFailureLogged) {
            mActiveSample->cameraApplicationFailureLogged = true;
            outShouldLogCameraFailure                     = true;
            outFrameIndex                                 = mActiveSample->sample.frameIndex;
        }
        return applied;
    }

    template <typename AcceptedAtFn>
    [[nodiscard]] OfflineRenderClockClearResult clearWithAcceptedAt(
        OfflineRenderClockToken               token,
        std::chrono::steady_clock::time_point now,
        AcceptedAtFn&&                        acceptedAtFn
    ) {
        if (!token) return {};
        std::scoped_lock lock(mMutex);
        if (!mActiveSample || mActiveSample->token.id != token.id) return {};

        if (mActiveSample->captureGeneration != 0 && mActiveSample->renderReturned) {
            if (auto const acceptedAt = acceptedAtFn(mActiveSample->captureGeneration)) {
                mRetryPolicy.recordSceneLatency(*acceptedAt - mActiveSample->renderReturnedAt);
            }
        }
        if (auto const retries = mActiveSample->sceneRetries; retries != 0) {
            mRetryPolicy.noteCompletedFrameRetries(
                mActiveSample->sample.frameIndex,
                retries,
                now - mActiveSample->sceneRetryStartedAt
            );
        }
        OfflineRenderClockClearResult result{
            .cameraContext     = std::move(mActiveSample->cameraContext),
            .captureGeneration = mActiveSample->captureGeneration,
            .existed           = true,
        };
        mActiveSample.reset();
        return result;
    }

    [[nodiscard]] OfflineRenderClockClearResult clear(
        OfflineRenderClockToken                              token,
        std::chrono::steady_clock::time_point                now,
        std::optional<std::chrono::steady_clock::time_point> acceptedAt = std::nullopt
    ) {
        return clearWithAcceptedAt(token, now, [acceptedAt](uint64_t) { return acceptedAt; });
    }

    [[nodiscard]] OfflineRenderClockClearResult reset() {
        std::scoped_lock              lock(mMutex);
        OfflineRenderClockClearResult result{};
        if (mActiveSample) {
            result.cameraContext     = std::move(mActiveSample->cameraContext);
            result.captureGeneration = mActiveSample->captureGeneration;
            result.existed           = true;
        }
        mActiveSample.reset();
        mLastRenderedSample.reset();
        return result;
    }

    [[nodiscard]] OfflineRenderRetrySummary takeRetrySummaryAndReset() {
        std::scoped_lock lock(mMutex);
        return mRetryPolicy.takeSummaryAndReset();
    }

private:
    uint64_t allocateTokenIdLocked() noexcept {
        auto const id = mNextTokenId++;
        if (mNextTokenId == 0) ++mNextTokenId;
        return id;
    }

    uint64_t allocateRenderSerialLocked() noexcept {
        auto const serial = mNextRenderSerial++;
        if (mNextRenderSerial == 0) ++mNextRenderSerial;
        return serial;
    }

    std::mutex                         mMutex;
    std::optional<ActiveClockSample>   mActiveSample;
    std::optional<AcquiredClockSample> mLastRenderedSample;
    uint64_t                           mNextTokenId{1};
    uint64_t                           mNextRenderSerial{1};
    OfflineRenderRetryPolicy           mRetryPolicy;
};

} // namespace playback::exporting
