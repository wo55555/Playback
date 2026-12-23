#pragma once

#include "playback/FeatureHost.h"
#include "playback/core/events/GameBus.h"
#include "playback/core/events/HotPathCapabilityTracker.h"
#include "playback/core/events/LifecycleBus.h"
#include "playback/core/events/Subscription.h"
#include "playback/game/PlatformHost.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace playback {
namespace core::recording { class Recorder; }
namespace core::replay { class Replayer; }
namespace exporting { class ExportSession; }
namespace editor { class EditorRuntimeHost; }
namespace editor::ui { class EditorRootView; }
namespace state {
class EditorContext;
namespace recording { class RecordingViewModel; }
namespace editor { class EditorViewModel; }
} // namespace state

struct EditorBinding {
    core::recording::Recorder& recorder;
    state::EditorContext& editorContext;
    state::recording::RecordingViewModel& recordingVm;
    state::editor::EditorViewModel& editorVm;
    editor::ui::EditorRootView& editorRoot;
};

struct LiveEditorBinding : EditorBinding {
    core::replay::Replayer& replayer;
};

enum class LifecycleState : std::uint8_t { Stopped, Starting, Running, Stopping, StoppingDeferred };

class Playback final {
public:
    // The host owns the context and must pump stop() to completion before unloading.
    explicit Playback(game::IPlatformHost& host);
    explicit Playback(game::Context& context = game::activeContext());
    ~Playback();
    Playback(Playback const&)            = delete;
    Playback& operator=(Playback const&) = delete;

    [[nodiscard]] game::IPlatformHost& platformHost() noexcept { return mHost; }
    [[nodiscard]] game::Status start();
    [[nodiscard]] core::events::LifecycleBusView lifecycleEvents() noexcept {
        return core::events::LifecycleBusView{mLifecycleBus};
    }
    [[nodiscard]] core::events::GameBusView gameEvents() noexcept { return core::events::GameBusView{mGameBus}; }
    [[nodiscard]] core::events::HotPathCapabilityTracker const& capabilityTracker() const noexcept {
        return mCapabilityTracker;
    }
    // Game owner only: capability updates and shutdown invalidate report references.
    [[nodiscard]] FeatureHost const& featureHost() const noexcept { return mFeatureHost; }
    // Game owner only: bind after start succeeds and release all borrows before stop().
    [[nodiscard]] std::optional<LiveEditorBinding> editorBinding() noexcept;
    [[nodiscard]] bool requestStop() noexcept;
    [[nodiscard]] game::Status stop();
    void releaseForAbruptExit() noexcept;
    [[nodiscard]] LifecycleState state() const noexcept;
    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] bool isStopping() const noexcept;
    [[nodiscard]] bool isSettled() const;
    [[nodiscard]] std::uint64_t generation() const noexcept;
    [[nodiscard]] bool renderReleaseRequested() const noexcept;
    void renderReleased(game::Status);
    void draw(game::SurfaceMetrics const&, float dtSeconds);

private:
    class CompatRecorderAdapter;
    void onTick(game::TickSample const&);
    void onClientUpdate(game::ClientUpdateSample const&);
    void onPacket(game::PacketView const&);
    void onSessionChanged(game::SessionState const&);
    void onCapabilitiesChanged(game::CapabilitySnapshot const&);
    game::Status updateCaptureMode(game::PacketCaptureMode);
    game::Status advanceShutdown();
    void subscribeEvents();
    void destroyOwners() noexcept;

    game::IPlatformHost& mHost;
    FeatureHost mFeatureHost;
    mutable std::mutex mMutex;
    LifecycleState mState{LifecycleState::Stopped};
    std::uint64_t mGeneration{};
    std::shared_ptr<std::atomic<bool>> mAccepting;
    std::shared_ptr<std::atomic<bool>> mOwnersAlive;
    std::size_t mDraws{};
    std::uint8_t mStopStep{};
    bool mDriving{}, mAbruptExit{}, mRenderRequested{};
    std::optional<game::Status> mRenderRelease;
    game::PacketCaptureMode mMode{game::PacketCaptureMode::Off};
    bool mCaptureAvailable{};
    std::unique_ptr<core::recording::Recorder> mRecorder;
    std::unique_ptr<CompatRecorderAdapter> mCompatRecorderAdapter;
    std::unique_ptr<core::replay::Replayer> mReplayer;
    std::unique_ptr<exporting::ExportSession> mExport;
    std::unique_ptr<editor::EditorRuntimeHost> mEditor;
    core::events::LifecycleBus mLifecycleBus;
    core::events::GameBus mGameBus;
    core::events::HotPathCapabilityTracker mCapabilityTracker;
    std::vector<core::events::Subscription> mEventSubscriptions;
};
} // namespace playback
