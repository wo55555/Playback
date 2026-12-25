#include "playback/screen/RecordControlsHooks.h"

#include "playback/Playback.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/recording/RecordingCommandFlow.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/state/RecordingViewModel.h"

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

detail::ScreenCallbackGate gRecordCallbacks;
std::atomic<int64_t>       gLastHudSignature{-1};

using core::ui::RecordUiState;
namespace mc = platform::windows::mc;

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
    return !mc::activePlayback().isRunning() || !mc::activeRecorder() || mc::simulationMode().isolated
        || mc::captureMode() == game::PacketCaptureMode::ReplayRequests || exporting::isExportActivityActive()
        || exporting::isOfflineRenderActivityActive();
}

[[nodiscard]] bool isThumbnailPending() noexcept {
    auto const* host = mc::activeRecorder();
    return host && host->isThumbnailPending();
}

RecordUiState recordUiState() {
    auto const* host = mc::activeRecorder();
    return core::ui::computeRecordUiState(replayContextActive(), host && host->isActive(), host && host->isPaused());
}

bool indicatorVisible() {
    return core::ui::isRecordingIndicatorVisible(
        recordUiState(),
        toCoreIndicatorPosition(recordingIndicatorPosition()),
        isThumbnailPending()
    );
}

std::string formatRecordedTime() {
    auto const* host = mc::activeRecorder();
    return core::ui::formatRecordedDuration(host ? static_cast<int>(host->recordedTicks()) : 0);
}

int64_t hudSignature() {
    auto const* host = mc::activeRecorder();
    return core::ui::computeRecordingHudSignature(
        recordUiState(),
        toCoreIndicatorPosition(recordingIndicatorPosition()),
        host ? static_cast<int>(host->recordedTicks()) : 0,
        host && host->isThumbnailPending()
    );
}

// Mirrors the vanilla "return to game" handler, which leaves the screen and then requests Exit.
::ui::ViewRequest closePauseScreen(PauseScreenController& ctrl) {
    std::shared_ptr<MinecraftScreenModel> const& model = ctrl.mMinecraftScreenModel;
    if (model) model->leaveScreen(std::string{}, false);
    return ::ui::ViewRequest::Exit;
}

// The save/cancel flows need the ImGui dialog layer; without it the recorder falls back to a direct save.
[[nodiscard]] bool recordDialogsAvailable() {
    auto& c = game::activeContext();
    return c.onOwner() && c.renderer && c.recordingDialog;
}

// Bedrock stores the dirty predicate independently from the value getter.
auto alwaysDirty() {
    return gRecordCallbacks.wrap([] { return true; });
}

template <class Controller, class Getter>
void bindRecordBool(Controller& ctrl, StringHash const& name, Getter getter) {
    ctrl.bindBool(name, gRecordCallbacks.wrap(getter), alwaysDirty());
}

void registerPauseControls(PauseScreenController& ctrl) {
    bindRecordBool(ctrl, StringHash("#playback_record_controls_visible"), [] {
        return recordUiState() != RecordUiState::Hidden;
    });
    bindRecordBool(ctrl, StringHash("#playback_record_active"), [] {
        return core::ui::isRecordingActiveState(recordUiState());
    });
    bindRecordBool(ctrl, StringHash("#playback_record_paused"), [] {
        return recordUiState() == RecordUiState::Paused;
    });
    bindRecordBool(ctrl, StringHash("#playback_record_idle"), [] { return recordUiState() == RecordUiState::Idle; });
    bindRecordBool(ctrl, StringHash("#playback_record_recording"), [] {
        return recordUiState() == RecordUiState::Recording;
    });

    auto* const controller = &ctrl;
    auto const  bindButton = [&ctrl](std::string_view name, auto handler) {
        ctrl.registerButtonPressedHandler(ctrl._getNameId(std::string(name)), gRecordCallbacks.wrap(handler));
    };
    using core::recording::RecordingCommand;
    using core::recording::RecordingDialogAction;
    auto const runCommand = [controller](RecordingCommand command) {
        auto* host = mc::activeRecorder();
        if (!host) return ::ui::ViewRequest::ConsumeEvent;
        bool starting = false;
        if (command == RecordingCommand::Toggle) {
            auto const uiState = recordUiState();
            if (uiState == RecordUiState::Hidden) return ::ui::ViewRequest::ConsumeEvent;
            starting = uiState == RecordUiState::Idle;
        }
        bool const dialogs = recordDialogsAvailable();
        auto const result = core::recording::executeRecordingCommand(
            *host, command, {.dialogsAvailable = dialogs, .openPendingSaveOnToggle = false}
        );
        if (!result.handled) return ::ui::ViewRequest::ConsumeEvent;
        // Finishing with dialogs closes the pause screen even if staging failed.
        if (!result.succeeded && !(command == RecordingCommand::Finish && dialogs)) {
            if (starting) playback::log::warn(game::activeContext(), "Failed to start recording: {}", result.error);
            return ::ui::ViewRequest::ConsumeEvent;
        }
        if (result.dialog == RecordingDialogAction::SaveName) {
            game::activeContext().recordingDialog->openDialog(state::recording::RecordDialogKind::SaveName);
        } else if (result.dialog == RecordingDialogAction::ConfirmCancel) {
            game::activeContext().recordingDialog->openDialog(state::recording::RecordDialogKind::ConfirmCancel);
        }
        return closePauseScreen(*controller);
    };
    bindButton(kButtonToggle, [runCommand](UIPropertyBag*) { return runCommand(RecordingCommand::Toggle); });
    bindButton(kButtonFinish, [runCommand](UIPropertyBag*) { return runCommand(RecordingCommand::Finish); });
    bindButton(kButtonCancel, [runCommand](UIPropertyBag*) { return runCommand(RecordingCommand::Cancel); });
}

void registerHudIndicator(HudScreenController& ctrl) {
    bindRecordBool(ctrl, StringHash("#playback_record_indicator_visible"), [] { return indicatorVisible(); });
    bindRecordBool(ctrl, StringHash("#playback_record_indicator_top_right_visible"), [] {
        return core::ui::isRecordingIndicatorVisibleAt(
            recordUiState(),
            toCoreIndicatorPosition(recordingIndicatorPosition()),
            core::ui::RecordingIndicatorPosition::TopRight,
            isThumbnailPending()
        );
    });
    bindRecordBool(ctrl, StringHash("#playback_record_indicator_top_left_visible"), [] {
        return core::ui::isRecordingIndicatorVisibleAt(
            recordUiState(),
            toCoreIndicatorPosition(recordingIndicatorPosition()),
            core::ui::RecordingIndicatorPosition::TopLeft,
            isThumbnailPending()
        );
    });
    bindRecordBool(ctrl, StringHash("#playback_record_is_recording"), [] {
        return recordUiState() == RecordUiState::Recording;
    });
    bindRecordBool(ctrl, StringHash("#playback_record_is_paused"), [] {
        return recordUiState() == RecordUiState::Paused;
    });
    ctrl.bindString(
        StringHash("#playback_record_status_text"),
        gRecordCallbacks.wrap([]() -> std::string {
            return core::ui::recordingStatusLabel(
                recordUiState(),
                "playback.recordControls.paused"_tr(),
                "playback.recordControls.recording"_tr()
            );
        }),
        alwaysDirty()
    );
    ctrl.bindString(
        StringHash("#playback_record_time_text"),
        gRecordCallbacks.wrap([] { return formatRecordedTime(); }),
        alwaysDirty()
    );
}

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
        auto registration = gRecordCallbacks.enterCall();
        this->origin();
        if (registration) registerPauseControls(*this);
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
        auto  registration = gRecordCallbacks.enterCall();
        auto* result       = this->origin(std::move(model), overlaySocialDrawerOnce);
        if (registration) registerPauseControls(*this);
        return result;
    }
};

template <typename T = ::HudScreenController>
struct HudRegisterEventsHook
: game::MemberHookBase<HudRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    using Base = game::MemberHookBase<HudRegisterEventsHook<T>, T, ll::memory::HookPriority::Normal, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::_registerEventHandlers; }

    void detour() {
        auto registration = gRecordCallbacks.enterCall();
        this->origin();
        if (registration) onHudRegisterEvents(*this);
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
        auto  registration = gRecordCallbacks.enterCall();
        auto* result       = this->origin(std::move(model));
        if (registration) onHudRegisterEvents(*this);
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
    auto call   = gRecordCallbacks.enterCall();
    auto result = origin();
    if (!call) return result;
    // HUD bindings only re-evaluate on a dirty tick; refresh once per displayed second or state change.
    auto const signature = hudSignature();
    if (signature != gLastHudSignature.exchange(signature)) {
        result =
            static_cast<::ui::DirtyFlag>(static_cast<uint>(result) | static_cast<uint>(::ui::DirtyFlag::UpdateBinds));
    }
    return result;
}

namespace {

bool gPauseHooked{};
bool gHudHooked{};
bool gTickHooked{};

} // namespace

void hookRecordControls(bool enable) {
    if (!enable) {
        if (!platform::windows::tryUnhookRecordControls())
            log::error(game::activeContext(), "Unable to remove all record controls hooks");
        return;
    }
    if (!gRecordCallbacks.active() && !gRecordCallbacks.idle()) {
        log::error(game::activeContext(), "Cannot reactivate recording controls while previous callbacks are outstanding");
        return;
    }
    if (!gPauseHooked) gPauseHooked = installPauseRegisterEventsHook();
    if (!gHudHooked) gHudHooked = installHudRegisterEventsHook();
    if (!gTickHooked) gTickHooked = HudRecordIndicatorTickHook::hook() == 0;
    gRecordCallbacks.open();
    if (!gPauseHooked) log::warn(game::activeContext(), "Pause-menu recording controls are unavailable");
    if (!gHudHooked || !gTickHooked) log::warn(game::activeContext(), "Recording indicator is unavailable");
}

} // namespace playback::screen

namespace playback::platform::windows {

bool tryUnhookRecordControls() {
    using namespace playback::screen;
    gRecordCallbacks.close();
    if (gTickHooked) gTickHooked = !HudRecordIndicatorTickHook::unhook();
    if (gHudHooked) gHudHooked = !uninstallHudRegisterEventsHook();
    if (gPauseHooked) gPauseHooked = !uninstallPauseRegisterEventsHook();
    if (!gRecordCallbacks.waitCallsIdle() || gTickHooked || gHudHooked || gPauseHooked) return false;
    gLastHudSignature = -1;
    return true;
}

} // namespace playback::platform::windows
