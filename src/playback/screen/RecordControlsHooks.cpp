#include "RecordControlsHooks.h"

#include "playback/Playback.h"
#include "playback/editor/ReplayUI.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplaySession.h"
#include "playback/state/recording/RecordingViewModel.h"

#include "ll/api/memory/Hook.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/RecordingHudModel.h"

#include "mc/client/gui/DirtyFlag.h"
#include "mc/client/gui/ViewRequest.h"
#include "mc/client/gui/controls/UIPropertyBag.h"
#include "mc/client/gui/screens/controllers/HudScreenController.h"
#include "mc/client/gui/screens/controllers/PauseScreenController.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/deps/core/string/StringHash.h"

#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace playback::screen {

namespace {

using namespace playback::i18n::literals;

constexpr std::string_view kButtonToggle = "button.playback_record_toggle";
constexpr std::string_view kButtonFinish = "button.playback_record_finish";
constexpr std::string_view kButtonCancel = "button.playback_record_cancel";

std::atomic<uint8_t> gIndicatorPosition{static_cast<uint8_t>(configuration::RecordingIndicatorPosition::TopRight)};
std::atomic<uint8_t> gLastVisibleIndicatorPosition{
    static_cast<uint8_t>(configuration::RecordingIndicatorPosition::TopRight)
};
int64_t gLastHudSignature = -1;

using core::ui::RecordUiState;

[[nodiscard]] core::ui::RecordingIndicatorPosition
toCoreIndicatorPosition(configuration::RecordingIndicatorPosition pos) noexcept {
    switch (pos) {
    case configuration::RecordingIndicatorPosition::Hidden:
        return core::ui::RecordingIndicatorPosition::Hidden;
    case configuration::RecordingIndicatorPosition::TopLeft:
        return core::ui::RecordingIndicatorPosition::TopLeft;
    case configuration::RecordingIndicatorPosition::TopRight:
    default:
        return core::ui::RecordingIndicatorPosition::TopRight;
    }
}

// Replay preview, the editor and export all run inside the replay session, which may outlive the replay level.
[[nodiscard]] bool replayContextActive() {
    auto const& session = replay::ReplaySession::getInstance();
    return Playback::getInstance().isReplayMode() || session.isActive() || session.isReplayWorldCleanupPending()
        || exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
}

RecordUiState recordUiState() {
    auto const& recorder = record::Recorder::getInstance();
    return core::ui::computeRecordUiState(replayContextActive(), recorder.isActive(), recorder.isPaused());
}

bool indicatorVisible() {
    return core::ui::isRecordingIndicatorVisible(
        recordUiState(),
        toCoreIndicatorPosition(recordingIndicatorPosition()),
        record::Recorder::getInstance().isThumbnailPending()
    );
}

std::string formatRecordedTime() {
    return core::ui::formatRecordedDuration(record::Recorder::getInstance().recordedTicks());
}

int64_t hudSignature() {
    return core::ui::computeRecordingHudSignature(
        recordUiState(),
        toCoreIndicatorPosition(recordingIndicatorPosition()),
        record::Recorder::getInstance().recordedTicks(),
        record::Recorder::getInstance().isThumbnailPending()
    );
}

// Mirrors the vanilla "return to game" handler, which leaves the screen and then requests Exit.
::ui::ViewRequest closePauseScreen(PauseScreenController& ctrl) {
    std::shared_ptr<MinecraftScreenModel> const& model = ctrl.mMinecraftScreenModel;
    if (model) model->leaveScreen(std::string{}, false);
    return ::ui::ViewRequest::Exit;
}

// The save/cancel flows need the ImGui dialog layer; without it the recorder falls back to a direct save.
[[nodiscard]] bool recordDialogsAvailable() { return editor::isReplayUiHooked(); }

void registerPauseControls(PauseScreenController& ctrl) {
    ctrl.bindBool(
        StringHash("#playback_record_controls_visible"),
        [] { return recordUiState() != RecordUiState::Hidden; },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_active"),
        [] {
            auto const state = recordUiState();
            return state == RecordUiState::Recording || state == RecordUiState::Paused;
        },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_paused"),
        [] { return recordUiState() == RecordUiState::Paused; },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_idle"),
        [] { return recordUiState() == RecordUiState::Idle; },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_recording"),
        [] { return recordUiState() == RecordUiState::Recording; },
        [] { return true; }
    );

    auto* const controller = &ctrl;
    ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(kButtonToggle)), [controller](UIPropertyBag*) {
        auto& recorder = record::Recorder::getInstance();
        switch (recordUiState()) {
        case RecordUiState::Hidden:
            return ::ui::ViewRequest::ConsumeEvent;
        case RecordUiState::Recording:
            recorder.pause();
            break;
        default:
            recorder.start();
            break;
        }
        return closePauseScreen(*controller);
    });
    ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(kButtonFinish)), [controller](UIPropertyBag*) {
        auto& recorder = record::Recorder::getInstance();
        if (!recorder.isActive()) return ::ui::ViewRequest::ConsumeEvent;
        if (!recordDialogsAvailable()) {
            recorder.stop();
            return closePauseScreen(*controller);
        }
        if (recorder.finishToPending()) editor::openRecordingDialog(state::recording::RecordDialogKind::SaveName);
        return closePauseScreen(*controller);
    });
    ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(kButtonCancel)), [controller](UIPropertyBag*) {
        auto& recorder = record::Recorder::getInstance();
        if (!recorder.isActive()) return ::ui::ViewRequest::ConsumeEvent;
        if (recordDialogsAvailable()) {
            editor::openRecordingDialog(state::recording::RecordDialogKind::ConfirmCancel);
        } else {
            recorder.discard();
        }
        return closePauseScreen(*controller);
    });
}

void registerHudIndicator(HudScreenController& ctrl) {
    ctrl.bindBool(
        StringHash("#playback_record_indicator_visible"),
        [] { return indicatorVisible(); },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_indicator_top_right_visible"),
        [] {
            return indicatorVisible()
                && recordingIndicatorPosition() == configuration::RecordingIndicatorPosition::TopRight;
        },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_indicator_top_left_visible"),
        [] {
            return indicatorVisible()
                && recordingIndicatorPosition() == configuration::RecordingIndicatorPosition::TopLeft;
        },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_is_recording"),
        [] { return recordUiState() == RecordUiState::Recording; },
        [] { return true; }
    );
    ctrl.bindBool(
        StringHash("#playback_record_is_paused"),
        [] { return recordUiState() == RecordUiState::Paused; },
        [] { return true; }
    );
    ctrl.bindString(
        StringHash("#playback_record_status_text"),
        []() -> std::string {
            return recordUiState() == RecordUiState::Paused ? "playback.recordControls.paused"_tr()
                                                            : "playback.recordControls.recording"_tr();
        },
        [] { return true; }
    );
    ctrl.bindString(StringHash("#playback_record_time_text"), [] { return formatRecordedTime(); }, [] { return true; });
}

[[maybe_unused]] void onPauseRegisterEvents(PauseScreenController& ctrl) { registerPauseControls(ctrl); }

[[maybe_unused]] void onHudRegisterEvents(HudScreenController& ctrl) {
    registerHudIndicator(ctrl);
    gLastHudSignature = -1;
}

template <typename T>
concept HasPauseRegisterEventHandlers = requires(T& c) { c._registerEventHandlers(); };

template <typename T>
concept HasPauseCtor = requires(T& c, std::shared_ptr<PauseScreenModel> model, bool overlaySocialDrawerOnce) {
    c.$ctor(std::move(model), overlaySocialDrawerOnce);
};

template <typename T>
concept HasHudRegisterEventHandlers = requires(T& c) { c._registerEventHandlers(); };

template <typename T>
concept HasHudCtor = requires(T& c, std::shared_ptr<ClientInstanceScreenModel> model) { c.$ctor(std::move(model)); };

template <typename T = ::PauseScreenController>
struct PauseRegisterEventsHook
: game::MemberHookBase<PauseRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<PauseRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_registerEventHandlers; }

    void detour() {
        this->origin();
        onPauseRegisterEvents(*this);
    }
};

template <typename T = ::PauseScreenController>
struct PauseCtorHook : game::MemberHookBase<
                           PauseCtorHook<T>,
                           T,
                           ll::memory::HookPriority::Normal,
                           void*(std::shared_ptr<PauseScreenModel>, bool)> {
    using Base = game::MemberHookBase<
        PauseCtorHook<T>,
        T,
        ll::memory::HookPriority::Normal,
        void*(std::shared_ptr<PauseScreenModel>, bool)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$ctor; }

    void* detour(std::shared_ptr<PauseScreenModel> model, bool overlaySocialDrawerOnce) {
        auto* result = this->origin(std::move(model), overlaySocialDrawerOnce);
        onPauseRegisterEvents(*this);
        return result;
    }
};

template <typename T = ::HudScreenController>
struct HudRegisterEventsHook
: game::MemberHookBase<HudRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<HudRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_registerEventHandlers; }

    void detour() {
        this->origin();
        onHudRegisterEvents(*this);
    }
};

template <typename T = ::HudScreenController>
struct HudCtorHook : game::MemberHookBase<
                         HudCtorHook<T>,
                         T,
                         ll::memory::HookPriority::Normal,
                         void*(std::shared_ptr<ClientInstanceScreenModel>)> {
    using Base = game::MemberHookBase<
        HudCtorHook<T>,
        T,
        ll::memory::HookPriority::Normal,
        void*(std::shared_ptr<ClientInstanceScreenModel>)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$ctor; }

    void* detour(std::shared_ptr<ClientInstanceScreenModel> model) {
        auto* result = this->origin(std::move(model));
        onHudRegisterEvents(*this);
        return result;
    }
};

template <typename T = ::PauseScreenController>
bool installPauseRegisterEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasPauseRegisterEventHandlers<T>) {
        return PauseRegisterEventsHook<T>::hook() == 0;
    } else if constexpr (HasPauseCtor<T>) {
        return PauseCtorHook<T>::hook() == 0;
    } else {
        return true;
    }
}

template <typename T = ::PauseScreenController>
bool uninstallPauseRegisterEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasPauseRegisterEventHandlers<T>) {
        return PauseRegisterEventsHook<T>::unhook();
    } else if constexpr (HasPauseCtor<T>) {
        return PauseCtorHook<T>::unhook();
    } else {
        return true;
    }
}

template <typename T = ::HudScreenController>
bool installHudRegisterEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasHudRegisterEventHandlers<T>) {
        return HudRegisterEventsHook<T>::hook() == 0;
    } else if constexpr (HasHudCtor<T>) {
        return HudCtorHook<T>::hook() == 0;
    } else {
        return true;
    }
}

template <typename T = ::HudScreenController>
bool uninstallHudRegisterEventsHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasHudRegisterEventHandlers<T>) {
        return HudRegisterEventsHook<T>::unhook();
    } else if constexpr (HasHudCtor<T>) {
        return HudCtorHook<T>::unhook();
    } else {
        return true;
    }
}

} // namespace

LL_TYPE_INSTANCE_HOOK(
    HudRecordIndicatorTickHook,
    ll::memory::HookPriority::Normal,
    HudScreenController,
    &HudScreenController::$tick,
    ::ui::DirtyFlag
) {
    auto result = origin();
    // HUD bindings only re-evaluate on a dirty tick; refresh once per displayed second or state change.
    auto const signature = hudSignature();
    if (signature != gLastHudSignature) {
        gLastHudSignature = signature;
        result =
            static_cast<::ui::DirtyFlag>(static_cast<uint>(result) | static_cast<uint>(::ui::DirtyFlag::UpdateBinds));
    }
    return result;
}

void hookRecordControls(bool enable) {
    static bool pauseHooked = false;
    static bool hudHooked   = false;
    static bool tickHooked  = false;
    if (enable) {
        if (!pauseHooked) pauseHooked = installPauseRegisterEventsHook();
        if (!hudHooked) hudHooked = installHudRegisterEventsHook();
        if (!tickHooked) tickHooked = HudRecordIndicatorTickHook::hook() == 0;
        if (!pauseHooked) ports::logWarn("Pause-menu recording controls are unavailable");
        if (!hudHooked || !tickHooked) ports::logWarn("Recording indicator is unavailable");
        return;
    }
    if (tickHooked) tickHooked = !HudRecordIndicatorTickHook::unhook();
    if (hudHooked) hudHooked = !uninstallHudRegisterEventsHook();
    if (pauseHooked) pauseHooked = !uninstallPauseRegisterEventsHook();
    gLastHudSignature = -1;
}

void setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition position) {
    auto const raw = static_cast<uint8_t>(position);
    gIndicatorPosition.store(raw, std::memory_order_relaxed);
    if (position != configuration::RecordingIndicatorPosition::Hidden) {
        gLastVisibleIndicatorPosition.store(raw, std::memory_order_relaxed);
    }
    if (auto* host = ports::tryPlatformHost()) {
        host->config().record.indicatorPosition = position;
    } else {
        Playback::getInstance().getConfig().record.indicatorPosition = position;
    }
}

configuration::RecordingIndicatorPosition recordingIndicatorPosition() {
    return static_cast<configuration::RecordingIndicatorPosition>(gIndicatorPosition.load(std::memory_order_relaxed));
}

void setRecordingIndicatorEnabled(bool enabled) {
    if (enabled) {
        auto const fallback = static_cast<configuration::RecordingIndicatorPosition>(
            gLastVisibleIndicatorPosition.load(std::memory_order_relaxed)
        );
        setRecordingIndicatorPosition(
            fallback == configuration::RecordingIndicatorPosition::Hidden
                ? configuration::RecordingIndicatorPosition::TopRight
                : fallback
        );
        return;
    }
    setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition::Hidden);
}

bool isRecordingIndicatorEnabled() {
    return recordingIndicatorPosition() != configuration::RecordingIndicatorPosition::Hidden;
}

} // namespace playback::screen
