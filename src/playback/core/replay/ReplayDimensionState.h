#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

namespace playback::core::replay {

enum class DimensionTransitionStatus : uint8_t { Pending, Dispatching, Succeeded, Failed, Cancelled };

struct DimensionTransitionRequest {
    std::atomic<DimensionTransitionStatus> status{DimensionTransitionStatus::Pending};
    std::atomic<bool>                      acknowledgmentFallbackQueued{false};
    uint64_t                               generation{};
};

struct PendingSnapshotApply {
    size_t   readerIndex{};
    bool     followRecordedPlayer{};
    bool     serverPlayerRelocated{};
    uint64_t dimensionGeneration{};
};

struct RecordedDimensionHeightRange {
    int32_t minimum{};
    int32_t maximum{};

    bool operator==(RecordedDimensionHeightRange const&) const = default;
};

[[nodiscard]] constexpr bool isValidRecordedHeightRange(int32_t minimum, int32_t maximum) noexcept {
    return minimum >= std::numeric_limits<int16_t>::min() && maximum <= std::numeric_limits<int16_t>::max()
        && minimum % 16 == 0 && maximum > minimum
        && (static_cast<int64_t>(maximum) - static_cast<int64_t>(minimum)) % 16 == 0;
}

struct RecordedDimensionDataPayload {
    std::string payload;
    bool        applied{false};
};

// Tracks one in-flight dimension change: request generation, pending snapshot apply, and settle timing.
class ReplayDimensionTransitionTracker {
public:
    ReplayDimensionTransitionTracker()                                                   = default;
    ~ReplayDimensionTransitionTracker()                                                  = default;
    ReplayDimensionTransitionTracker(ReplayDimensionTransitionTracker const&)            = delete;
    ReplayDimensionTransitionTracker& operator=(ReplayDimensionTransitionTracker const&) = delete;
    ReplayDimensionTransitionTracker(ReplayDimensionTransitionTracker&&)                 = delete;
    ReplayDimensionTransitionTracker& operator=(ReplayDimensionTransitionTracker&&)      = delete;

    // Cancels any active request, allocates the next generation, and returns a Pending request for it.
    // The transition stays inactive until activate() commits it.
    std::shared_ptr<DimensionTransitionRequest> prepareTransition();

    // Commits a request from prepareTransition() as the active transition.
    void activate(
        std::shared_ptr<DimensionTransitionRequest> request,
        int32_t                                     targetDimensionId,
        PendingSnapshotApply                        snapshotApply,
        std::chrono::steady_clock::time_point       now
    );

    // Cancels any active request, then starts a new transition stamped with the next generation.
    uint64_t beginTransition(
        int32_t                               targetDimensionId,
        PendingSnapshotApply                  snapshotApply,
        std::chrono::steady_clock::time_point now
    );

    // Bumps the generation and cancels the active request without starting a replacement.
    // The next beginTransition therefore skips one generation, matching a superseded transition.
    void supersede() noexcept;

    // Cancels the request only while it is still Pending, then drops the in-flight state.
    // A request that already left Pending is left untouched and the call returns false.
    bool cancelIfPending() noexcept;

    void cancelActive() noexcept;

    // Records the generation as completed and clears the in-flight state, leaving the request
    // object itself alone so a caller can still read it.
    void noteCompleted(uint64_t generation) noexcept;

    void markCompleted(uint64_t generation) noexcept;
    void reset() noexcept;

    [[nodiscard]] bool                                        isPending() const noexcept;
    [[nodiscard]] std::optional<int32_t>                      pendingDimensionId() const noexcept;
    [[nodiscard]] uint64_t                                    generation() const noexcept;
    [[nodiscard]] std::atomic<uint64_t>&                      generationCounter() noexcept;
    [[nodiscard]] uint64_t                                    completedGeneration() const noexcept;
    [[nodiscard]] std::shared_ptr<DimensionTransitionRequest> request() const noexcept;
    [[nodiscard]] std::optional<PendingSnapshotApply>         pendingSnapshotApply() const noexcept;
    [[nodiscard]] std::optional<PendingSnapshotApply>&        mutablePendingSnapshotApply() noexcept;
    [[nodiscard]] int                                         settledUpdates() const noexcept;
    void                                                      setSettledUpdates(int updates) noexcept;
    [[nodiscard]] std::chrono::steady_clock::time_point       startedAt() const noexcept;
    [[nodiscard]] int64_t elapsedMs(std::chrono::steady_clock::time_point now) const noexcept;

private:
    std::optional<int32_t>                      mPendingDimensionId;
    std::atomic<bool>                           mTransitionPending{false};
    std::optional<PendingSnapshotApply>         mPendingSnapshotApply;
    std::shared_ptr<DimensionTransitionRequest> mRequest;
    int                                         mSettledUpdates{0};
    std::atomic<uint64_t>                       mGeneration{0};
    uint64_t                                    mCompletedGeneration{0};
    std::chrono::steady_clock::time_point       mStartedAt{};
};

} // namespace playback::core::replay
