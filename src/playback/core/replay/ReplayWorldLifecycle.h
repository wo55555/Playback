#pragma once

#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/ports/IGameRuntime.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace playback::core::replay {

enum class ReplayWorldPhase : uint8_t {
    Idle,
    LeavingExistingWorld,
    LaunchingWorld,
    InReplayWorld,
    LeavingReplayWorld,
    DeletingWorld,
};

// Manages temporary replay world creation, transition state machine, and cleanup
// strictly through ports::IGameRuntime.
class ReplayWorldLifecycle {
public:
    struct StartWorldOutcome {
        bool        ok{false};
        std::string error;
    };

    struct TickOutcome {
        bool        justEnteredReplayWorld{false};
        bool        launchFailed{false};
        std::string failureReason;
        bool        justFinishedCleanup{false};
    };

    ReplayWorldLifecycle()                                       = default;
    ~ReplayWorldLifecycle()                                      = default;
    ReplayWorldLifecycle(ReplayWorldLifecycle const&)            = delete;
    ReplayWorldLifecycle& operator=(ReplayWorldLifecycle const&) = delete;
    ReplayWorldLifecycle(ReplayWorldLifecycle&&)                 = delete;
    ReplayWorldLifecycle& operator=(ReplayWorldLifecycle&&)      = delete;

    void setPhaseChangeCallback(std::function<void()> callback);
    void sweepOrphanWorldsIfIdle(ports::IGameRuntime& runtime);

    [[nodiscard]] StartWorldOutcome beginReplayWorld(ports::IGameRuntime& runtime, ReplayWorldSpec const& spec);
    void                            beginStop(ports::IGameRuntime& runtime);
    TickOutcome                     tick(ports::IGameRuntime& runtime, float dtSeconds);

    [[nodiscard]] ReplayWorldPhase      phase() const noexcept;
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept;
    [[nodiscard]] bool                  hasLaunchedReplayWorld() const noexcept;
    [[nodiscard]] bool                  isTransitioning() const noexcept;
    [[nodiscard]] std::string           statusBanner() const;
    [[nodiscard]] std::string           activeLevelId() const;
    [[nodiscard]] std::string           expectedWorldName() const;
    [[nodiscard]] std::filesystem::path activeWorldDir() const;

    void reset(ports::IGameRuntime* runtime = nullptr) noexcept;

private:
    struct LaunchResult {
        explicit LaunchResult(uint64_t generation) : generation(generation) {}

        uint64_t const    generation;
        std::atomic<bool> ready{false};
        std::mutex        mutex;
        bool              ok{false};
        std::string       error;
    };

    void               dispatchLaunch(ports::IGameRuntime& runtime, uint64_t generation);
    [[nodiscard]] bool matchesLaunchLocked(ports::ActiveWorldIdentity const& identity, bool inServer) const;
    void               clearActiveWorldLocked() noexcept;
    void               resetTimersLocked() noexcept;

    // Serialize native enqueue/cancel without holding mMutex across runtime calls.
    std::mutex                    mLaunchDispatchMutex;
    mutable std::mutex            mMutex;
    std::atomic<ReplayWorldPhase> mPhase{ReplayWorldPhase::Idle};
    std::atomic<bool>             mHasLaunchedReplayWorld{false};
    std::atomic<bool>             mOrphanSweepDone{false};

    std::string           mActiveLevelId;
    std::string           mExpectedWorldName;
    uint64_t              mPreLaunchWorldSessionId{0};
    uint64_t              mLaunchGeneration{0};
    bool                  mIdentityWarningLogged{false};
    std::filesystem::path mActiveWorldDir;
    ReplayWorldSpec       mActiveSpec{};
    std::string           mPendingDeleteWorldId;
    std::filesystem::path mPendingDeleteWorldDir;

    float                         mWorldPhaseElapsedSec{0.0f};
    float                         mLeaveSettleSec{0.0f};
    float                         mLaunchSettleSec{0.0f};
    float                         mLeaveGraceSec{0.0f};
    bool                          mDeleteAsyncDispatched{false};
    std::shared_ptr<LaunchResult> mLaunchResult;
    std::function<void()>         mPhaseChangeCallback;
};

} // namespace playback::core::replay
