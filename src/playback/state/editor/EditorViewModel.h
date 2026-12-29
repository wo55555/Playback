#pragma once

#include "playback/configuration/PreferencesStore.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/utils/StateStore.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/game/PlatformHost.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"
#include "playback/state/editor/EditorUiAction.h"
#include "playback/state/editor/EditorUiState.h"
#include "playback/state/FeedbackQueue.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>

namespace playback::state::editor {

enum class BlockPickState { Miss, Pending, Hit };
struct BlockPickResult {
    BlockPickState     state{BlockPickState::Miss};
    std::array<int, 3> blockPos{};
};

struct AgentControlUiState {
    bool        available    = false;
    bool        enabled      = false;
    bool        running      = false;
    bool        debugEnabled = false;
    int         port         = 25695;
    std::string address;
    std::string maskedToken;
    std::string lastError;
};

class EditorViewModel {
public:
    using SubmitDomainAction    = std::function<void(state::EditorAction)>;
    using TimelineActionHandler = std::function<void(TimelineIntent const&)>;

    struct RuntimeCallbacks {
        std::function<void(core::ui::UiScaleTier)>                     onUiScaleTierChanged;
        std::function<void(float)>                                     onUiScaleFactorChanged;
        std::function<void(core::ui::LayoutPreference)>                onLayoutPreferenceChanged;
        std::function<void(std::optional<core::ui::InputMode>)>        onSimulatedInputModeChanged;
        std::function<void(visuals::HudElement, bool)>                 onHudElementShownChanged;
        std::function<bool(visuals::HudElement)>                       queryHudElementShown;
        std::function<void(bool)>                                      onPreviewAudioMutedChanged;
        std::function<void(float)>                                     onPreviewAudioVolumeChanged;
        std::function<void(bool)>                                      onPreviewAudioSilentWhilePausedChanged;
        std::function<PreviewAudioUiState()>                           queryPreviewAudio;
        std::function<bool()>                                          queryPreviewAudioMuted;
        std::function<float()>                                         queryPreviewAudioVolume;
        std::function<bool()>                                          queryPreviewAudioSilentWhilePaused;
        std::function<void(configuration::RecordingIndicatorPosition)> onRecordingIndicatorChanged;
        std::function<void(std::optional<int>, std::optional<int>)>    onExportRangeChanged;
        std::function<void(bool, int)>                                 onMarkExportPoint;
        std::function<void()>                                          onClearExportRange;
        std::function<std::string(state::EditorHistoryEvent const&)>   formatHistoryToast;
        std::function<AgentControlUiState()>                           queryAgentControl;
        std::function<AgentControlUiState(bool enabled, int port)>     applyAgentControl;
        std::function<std::string()>                                   copyAgentControlAiInstructions;
        std::function<std::string()>                                   copyAgentControlMcpCommand;
    };

    explicit EditorViewModel(
        configuration::PreferencesStore* prefsStore         = nullptr,
        game::Context*                   context            = nullptr,
        SubmitDomainAction               submitDomainAction = {}
    );
    explicit EditorViewModel(
        configuration::PreferencesStore* prefsStore,
        game::IPlatformHost&             host,
        SubmitDomainAction               submitDomainAction = {}
    );

    void setPreferencesStore(configuration::PreferencesStore* prefsStore);
    void setGameContext(game::Context* context);
    void setPlatformHost(game::IPlatformHost* host) noexcept;
    void setDomainSubmitter(SubmitDomainAction submitDomainAction);
    void setTimelineActionHandler(TimelineActionHandler handler);
    void setRuntimeCallbacks(RuntimeCallbacks callbacks);

    [[nodiscard]] bool hasAgentControl() const noexcept { return static_cast<bool>(mCallbacks.queryAgentControl); }
    [[nodiscard]] AgentControlUiState queryAgentControl() const {
        return mCallbacks.queryAgentControl ? mCallbacks.queryAgentControl() : AgentControlUiState{};
    }
    [[nodiscard]] AgentControlUiState applyAgentControl(bool enabled, int port) const {
        return mCallbacks.applyAgentControl ? mCallbacks.applyAgentControl(enabled, port) : AgentControlUiState{};
    }
    [[nodiscard]] std::string copyAgentControlAiInstructions() const {
        return mCallbacks.copyAgentControlAiInstructions ? mCallbacks.copyAgentControlAiInstructions() : std::string{};
    }
    [[nodiscard]] std::string copyAgentControlMcpCommand() const {
        return mCallbacks.copyAgentControlMcpCommand ? mCallbacks.copyAgentControlMcpCommand() : std::string{};
    }

    void initialize();
    void savePreferences();
    void setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition pos);
    void resetSession();

    void syncDomainState(state::EditorState const& domain, float dtSeconds);
    void dispatch(EditorUiAction const& action);

    [[nodiscard]] EditorUiState const&                         uiState() const noexcept;
    [[nodiscard]] core::util::StateStore<EditorUiState> const& store() const noexcept;
    [[nodiscard]] bool                                         canOpenExport() const noexcept;

    [[nodiscard]] state::editing::model::SelectionModel&       selection() noexcept;
    [[nodiscard]] state::editing::model::SelectionModel const& selection() const noexcept;

    [[nodiscard]] std::optional<std::array<int, 3>>
    pickBlock(std::array<float, 3> const& origin, std::array<float, 3> const& direction, float maxDistance) const;

    [[nodiscard]] std::uint64_t
    requestBlockPick(std::array<float, 3> const& origin, std::array<float, 3> const& direction, float maxDistance);

    [[nodiscard]] BlockPickResult pollBlockPick(std::uint64_t token) const;

private:
    configuration::PreferencesStore*      mPreferencesStore{nullptr};
    game::IPlatformHost*                  mGameHost{nullptr};
    std::uint64_t                         mPickToken{};
    std::shared_ptr<std::atomic_bool>     mPickCancelled;
    std::shared_future<BlockPickResult>   mPendingPick;
    SubmitDomainAction                    mSubmitDomainAction;
    TimelineActionHandler                 mTimelineActionHandler;
    RuntimeCallbacks                      mCallbacks{};
    core::util::StateStore<EditorUiState> mStore{};
    feedback::FeedbackQueue               mFeedback{};
    exporting::ExportState                mLastExportState{exporting::ExportState::Idle};
    std::uint64_t                         mLastHistoryEventSeq{0};
    std::uint64_t                         mFocusSeq{0};
    std::uint64_t                         mExportPresetSeq{0};
    std::uint64_t                         mIntentSeq{0};
};

} // namespace playback::state::editor
