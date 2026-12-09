#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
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

    // Cancels any active request, then starts a new transition stamped with the next generation.
    uint64_t beginTransition(
        int32_t                               targetDimensionId,
        PendingSnapshotApply                  snapshotApply,
        std::chrono::steady_clock::time_point now
    );

    void cancelActive() noexcept;
    void markCompleted(uint64_t generation) noexcept;
    void reset() noexcept;

    [[nodiscard]] bool                                        isPending() const noexcept;
    [[nodiscard]] std::optional<int32_t>                      pendingDimensionId() const noexcept;
    [[nodiscard]] uint64_t                                    generation() const noexcept;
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
