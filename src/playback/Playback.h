#pragma once

#include "playback/FeatureHost.h"
#include "playback/core/events/GameBus.h"
#include "playback/core/events/HotPathCapabilityTracker.h"
#include "playback/core/events/LifecycleBus.h"
#include "playback/core/events/Subscription.h"
#include "playback/game/PlatformHost.h"
#include "playback/state/ControlHost.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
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
    // Agent control plane (default OFF; lazy-started only when enabled).
    // Direct API: persists and applies the full config (unlike the Settings UI hook, which only updates enabled/port).
    [[nodiscard]] bool setAgentControlConfig(state::ControlConfig const& config, std::string& outError);
    [[nodiscard]] control::ControlHost::Status agentControlStatus() const;
    [[nodiscard]] std::string agentControlAiInstructions() const;
    [[nodiscard]] std::string agentControlMcpRegistrationCommand() const;
    void setAgentUiTreeReader(control::ControlHost::ReadUiTreeFn reader);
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
    struct ControlEnvOverrides {
        std::optional<bool> enabled;
        std::optional<bool> debugEnabled;
        std::optional<int>  port;
    };
    static ControlEnvOverrides readAgentControlEnvOverrides() noexcept;
    static state::ControlConfig resolveEffectiveControlConfig(
        state::ControlConfig const& persisted,
        ControlEnvOverrides const&  overrides
    ) noexcept;
    void initAgentControlOnStart();
    [[nodiscard]] bool applyAgentControlConfigLocked(
        state::ControlConfig const& persistedConfig,
        state::ControlConfig const& effectiveConfig,
        std::string&                outError
    );
    void stopControlHost() noexcept;
    void publishControlSnapshot();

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
    mutable std::mutex mControlOpMutex;
    mutable std::mutex mControlMutex;
    std::atomic<bool> mControlActive{false};
    std::atomic<bool> mControlSnapshotDirty{true};
    state::ControlConfig mPersistedControlConfig{};
    state::ControlConfig mControlConfig{};
    ControlEnvOverrides  mControlEnvOverrides{};
    std::filesystem::path mControlConfigPath;
    std::filesystem::path mControlEndpointPath;
    std::string mControlLastError;
    control::ControlHost::ReadUiTreeFn mAgentUiTreeReader;
    std::unique_ptr<control::ControlHost> mControlHost;
    std::uint64_t mLastControlRevision{};
    std::int32_t mLastControlTick{-1};
    std::chrono::steady_clock::time_point mLastControlPublish{};
    core::events::LifecycleBus mLifecycleBus;
    core::events::GameBus mGameBus;
    core::events::HotPathCapabilityTracker mCapabilityTracker;
    std::vector<core::events::Subscription> mEventSubscriptions;
};
} // namespace playback
