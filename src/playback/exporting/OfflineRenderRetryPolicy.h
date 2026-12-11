#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace playback::exporting {

struct OfflineRenderRetrySummary {
    uint32_t                            earlyRetries{};
    uint32_t                            lostRetries{};
    uint32_t                            framesRetried{};
    uint32_t                            maxFrameRetries{};
    uint64_t                            maxFrameRetriesFrame{};
    std::chrono::steady_clock::duration maxFrameRetrying{};
};

struct OfflineRenderRetryDecision {
    bool     shouldRetry{false};
    bool     early{false};
    uint32_t attempt{0};
    int64_t  waitedMs{0};
    int64_t  retryingMs{0};
};

class OfflineRenderRetryPolicy {
public:
    static constexpr auto kMissedSceneRetryDelay = std::chrono::milliseconds(250);
    // A render can return without its scene ever reaching the submit hook; the wait scales with observed latency.
    static constexpr auto   kMinLostSceneRetryDelay = std::chrono::milliseconds(250);
    static constexpr auto   kMaxLostSceneRetryDelay = std::chrono::milliseconds(2000);
    static constexpr size_t kSceneLatencyWindow     = 64;
    static constexpr size_t kMinSceneLatencySamples = 8;
    static constexpr int    kSceneLatencyMargin     = 3;
    // Accepted scenes have always arrived before the first overlay submit that entered after the permit.
    static constexpr uint32_t kLostSceneOverlaySubmits = 3;
    // Overlay-driven retries are fast, so the bound is wall time rather than attempts.
    static constexpr auto     kMaxSceneRetryDuration = std::chrono::seconds(120);
    static constexpr uint32_t kMaxMissedSceneRetries = 100'000;

    [[nodiscard]] std::chrono::steady_clock::duration lostSceneRetryDelay() const noexcept {
        if (mRecentCount < kMinSceneLatencySamples) return kMaxLostSceneRetryDelay;
        auto const worst =
            *std::max_element(mRecent.begin(), mRecent.begin() + static_cast<std::ptrdiff_t>(mRecentCount));
        return std::clamp<std::chrono::steady_clock::duration>(
            worst * kSceneLatencyMargin,
            kMinLostSceneRetryDelay,
            kMaxLostSceneRetryDelay
        );
    }

    void recordSceneLatency(std::chrono::steady_clock::duration latency) noexcept {
        mRecent[mRecentNext] = std::max(latency, std::chrono::steady_clock::duration::zero());
        mRecentNext          = (mRecentNext + 1) % kSceneLatencyWindow;
        mRecentCount         = std::min(mRecentCount + 1, kSceneLatencyWindow);
    }

    [[nodiscard]] OfflineRenderRetryDecision evaluateAndRecordRetry(
        std::chrono::steady_clock::time_point  now,
        std::chrono::steady_clock::time_point  renderReturnedAt,
        std::chrono::steady_clock::time_point& retryStartedAt,
        uint32_t&                              sceneRetries,
        bool                                   earlyMissed,
        uint32_t                               overlaysAfterPermit
    ) noexcept {
        if (sceneRetries >= kMaxMissedSceneRetries) return {};
        if (sceneRetries != 0 && now - retryStartedAt >= kMaxSceneRetryDuration) return {};

        auto const sinceReturn = now - renderReturnedAt;
        bool const due         = overlaysAfterPermit >= kLostSceneOverlaySubmits
                      || sinceReturn >= (earlyMissed ? kMissedSceneRetryDelay : lostSceneRetryDelay());
        if (!due) return {};

        if (sceneRetries == 0) retryStartedAt = now;
        ++(earlyMissed ? mSummary.earlyRetries : mSummary.lostRetries);
        auto const attempt = ++sceneRetries;
        return OfflineRenderRetryDecision{
            .shouldRetry = true,
            .early       = earlyMissed,
            .attempt     = attempt,
            .waitedMs    = std::chrono::duration_cast<std::chrono::milliseconds>(sinceReturn).count(),
            .retryingMs  = std::chrono::duration_cast<std::chrono::milliseconds>(now - retryStartedAt).count(),
        };
    }

    void noteCompletedFrameRetries(
        uint64_t                            frameIndex,
        uint32_t                            retries,
        std::chrono::steady_clock::duration retryDuration
    ) noexcept {
        if (retries == 0) return;
        ++mSummary.framesRetried;
        if (retries > mSummary.maxFrameRetries) {
            mSummary.maxFrameRetries      = retries;
            mSummary.maxFrameRetriesFrame = frameIndex;
            mSummary.maxFrameRetrying     = std::max(retryDuration, std::chrono::steady_clock::duration::zero());
        }
    }

    [[nodiscard]] OfflineRenderRetrySummary takeSummaryAndReset() noexcept {
        auto const summary = mSummary;
        reset();
        return summary;
    }

    void reset() noexcept {
        mRecent.fill({});
        mRecentCount = 0;
        mRecentNext  = 0;
        mSummary     = {};
    }

private:
    std::array<std::chrono::steady_clock::duration, kSceneLatencyWindow> mRecent{};
    size_t                                                               mRecentCount{};
    size_t                                                               mRecentNext{};
    OfflineRenderRetrySummary                                            mSummary{};
};

} // namespace playback::exporting
