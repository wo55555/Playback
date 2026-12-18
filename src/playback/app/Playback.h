#pragma once

#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>

namespace playback::app {

enum class LifecycleState : std::uint8_t { Stopped, Starting, Running, Stopping, StoppingDeferred };

struct LifecycleCallbacks {
    game::IngressCallbacks                                                  ingress;
    std::function<void()>                                                   onStopRecording;
    std::function<void()>                                                   onStopReplay;
    std::function<void()>                                                   onStopExport;
    std::function<void()>                                                   onJoinWorkers;
    std::function<void(std::uint8_t stepNumber, std::string_view stepName)> onShutdownStep;
};

class Playback final {
public:
    Playback();
    explicit Playback(game::Context& context);
    ~Playback();
    Playback(const Playback&)            = delete;
    Playback& operator=(const Playback&) = delete;
    Playback(Playback&&)                 = delete;
    Playback& operator=(Playback&&)      = delete;

    // The context is borrowed. Finish deferred shutdown on the owner thread before destruction.
    // After stop succeeds, start probes the same context and installs a fresh ingress generation.
    game::Status start(LifecycleCallbacks callbacks = {});
    bool         requestStop() noexcept;
    game::Status stop();
    void         releaseForAbruptExit() noexcept;

    [[nodiscard]] LifecycleState           state() const noexcept;
    [[nodiscard]] bool                     isRunning() const noexcept;
    [[nodiscard]] bool                     isStopping() const noexcept;
    [[nodiscard]] std::uint64_t            generation() const noexcept;
    [[nodiscard]] bool                     isSettled() const;
    [[nodiscard]] game::CapabilitySnapshot capabilities() const;
    [[nodiscard]] game::SessionState       sessionState() const;

    game::Status refreshCapabilities(game::RefreshReason reason);
    game::Result<game::Ticket>
    postWork(game::WorldGuard guard, std::function<void()> task, std::function<void(game::TaskOutcome)> completion);
    game::Status launchWorld(const game::LaunchWorldRequest& request);
    game::Status leaveWorld(game::WorldGuard guard);
    game::Status setInputAuthority(const game::InputAuthorityState& input);
    game::Result<game::Ticket>
    requestFrameCapture(game::FrameCaptureRequest request, std::function<void(game::FrameCaptureReceipt)> completion);
    game::Result<game::Ticket> startAudioCapture(
        std::function<void(game::AudioChunk)>   onChunk,
        std::function<void(game::AudioReceipt)> completion
    );

private:
    struct Cycle;
    template <class F>
    auto         admit(const char* primitive, F operation) -> decltype(operation());
    game::Status shutdown(bool requestOnly, bool& requested);
    game::Status driveShutdown(const std::shared_ptr<Cycle>& cycle, bool requestOnly);
    game::Status advance(Cycle& cycle, bool requestOnly);

    game::Context&         mContext;
    mutable std::mutex     mMutex;
    std::shared_ptr<Cycle> mCycle;
    LifecycleState         mState{LifecycleState::Stopped};
    std::uint64_t          mGeneration{0};
    std::size_t            mAdmissions{0};
    bool                   mDriving{false};
    bool                   mAbruptExit{false};
};

} // namespace playback::app
