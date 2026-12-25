#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

// A seek that never lands must not hide the world for good.
inline constexpr std::chrono::milliseconds kDefaultMaxFreezeDuration = std::chrono::seconds(30);
// bgfx presents a frame after the main thread submits it, so the first resumed presents can still be empty.
inline constexpr uint32_t kDefaultResumeGuardFrames = 3u;

enum class SeekFreezeEndReason : uint8_t {
    SeekDone,
    Dimension,
    ScreenClose,
    Export,
    Inactive,
    Timeout,
};

[[nodiscard]] std::string_view seekFreezeEndReasonName(SeekFreezeEndReason reason) noexcept;

struct SeekFreezeInputs {
    bool replayActive{false};
    bool joinedReplayWorld{false};
    bool exportActive{false};
    bool seekPending{false};
    bool dimensionTransitionPending{false};
    bool waitingForScreenClose{false};
};

struct SeekFreezeEndSummary {
    SeekFreezeEndReason reason{SeekFreezeEndReason::Timeout};
    uint64_t            skippedFrames{0};
    int64_t             durationMs{0};
};

struct SeekFreezeStepResult {
    bool                                skipGraphicsUpdate{false};
    bool                                beganFreeze{false};
    std::optional<SeekFreezeEndSummary> endedFreeze;
};

// Pure state machine deciding when replay seek catch-up freezes graphics updates and viewport presentation.
// evaluateGraphicsUpdate, noteGraphicsUpdatePresented, and reset run on the main thread; isDisplayFrozen is safe on
// the render thread.
class SeekFreezeController {
public:
    explicit SeekFreezeController(
        std::chrono::milliseconds maxFreezeDuration = kDefaultMaxFreezeDuration,
        uint32_t                  resumeGuardFrames = kDefaultResumeGuardFrames
    ) noexcept;

    [[nodiscard]] SeekFreezeStepResult
    evaluateGraphicsUpdate(SeekFreezeInputs const& inputs, std::chrono::steady_clock::time_point now) noexcept;

    void noteGraphicsUpdatePresented() noexcept;
    void reset() noexcept;

    [[nodiscard]] bool isDisplayFrozen() const noexcept;

private:
    struct FreezeEpisode {
        std::chrono::steady_clock::time_point startedAt;
        uint64_t                              skippedFrames{0};
    };

    [[nodiscard]] SeekFreezeEndSummary
    endEpisode(SeekFreezeEndReason reason, std::chrono::steady_clock::time_point now) noexcept;

    std::chrono::milliseconds    mMaxFreezeDuration;
    uint32_t                     mResumeGuardFrames;
    std::optional<FreezeEpisode> mEpisode;
    bool                         mTimedOut{false};
    std::atomic<bool>            mFrozen{false};
    std::atomic<uint32_t>        mFramesSinceResume;
};

} // namespace playback::core::replay
