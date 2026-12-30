#include "playback/platform/android/renderer/AndroidHudOverlay.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/recording/RecordingCommandFlow.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/Replayer.h"
#include "playback/core/ui/FloatingPillModel.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/Env.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/renderer/AndroidFilePickerOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/EditorContext.h"
#include "playback/state/RecordingViewModel.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace playback::platform::android {

namespace {

enum class Action { Browser, Toggle, Finish, Cancel };
struct HudFrame {
    NativeUiSnapshot native;
    game::WorldGuard guard{};
    bool inWorld{}, showPill{}, browserVisible{};
    bool dialogVisible{}, consumeAllInput{}, showEditorUiRecovery{};
    bool suppressEditorDraw{};
    bool nativeMenuOpen{}, exportingNow{}, replayOrExportActive{};
    bool baseSuppressEditorDraw{}, baseShowEditorUiRecovery{};
    std::string banner;
};

// Neither the native hooks nor EGL retain references to Playback's game-thread owners.
std::mutex hudMutex;
HudFrame published;
// Render-only state missing from the game thread's editor snapshot. Protected by hudMutex.
struct OverlaySurfaces {
    bool modalOpen{};
    bool expandedSheetOpen{};
};
OverlaySurfaces renderedSurfaces;
bool wasPauseScreenOpen = false;
bool wasNativeMenuOpen = false;
bool pendingRestoreEditorUi = false;
std::vector<Action> pending;

void warnBrowserRejected(std::string_view reason) {
    static thread_local std::chrono::steady_clock::time_point nextWarning{};
    auto const now = std::chrono::steady_clock::now();
    if (now < nextWarning) return;
    nextWarning = now + std::chrono::seconds(5);
    playback::log::warn(game::activeContext(), "AndroidHudOverlay: OpenReplayBrowser rejected: {}", reason);
}

void submit(Action action) {
    {
        std::lock_guard lock(hudMutex);
        if (action != Action::Browser) {
            if (published.native.recordState != NativeRecordUiState::Hidden) pending.push_back(action);
            return;
        }
        if (!published.replayOrExportActive) {
            pending.push_back(action);
            return;
        }
    }
    warnBrowserRejected("replay or export active");
}

NativeIndicatorPos indicatorPosition() {
    using Position = configuration::RecordingIndicatorPosition;
    switch (screen::recordingIndicatorPosition()) {
    case Position::TopLeft: return NativeIndicatorPos::TopLeft;
    case Position::TopRight: return NativeIndicatorPos::TopRight;
    default: return NativeIndicatorPos::Hidden;
    }
}

// Some host bindings only expose the recorder and the editor command queue.
template <class Binding>
core::replay::Replayer* boundReplayer(Binding& binding) {
    if constexpr (requires { binding.replayer; }) return &binding.replayer;
    return nullptr;
}

std::string localizedHudLabel(char const* key, char const* fallback) {
    std::string text = i18n::tr(key);
    if (text.empty() || text == key) {
        return fallback;
    }
    return text;
}

void drawFloatingGlassPill(
    int                          surfaceW,
    int                          surfaceH,
    float                        dpiScale,
    bool                         recording,
    int                          recordedTicks,
    bool                         inWorld,
    core::ui::FloatingPillState& pill
) {
    core::ui::FloatingPillInput const input{
        .surfaceW      = surfaceW,
        .surfaceH      = surfaceH,
        .dpiScale      = dpiScale,
        .safeArea      = AndroidEglOverlay::instance().safeAreaInsets(),
        .inWorld       = inWorld,
        .recording     = recording,
        .recordedTicks = recordedTicks,
        .measuredWidthPx = pill.renderedWidth,
    };
    core::ui::FloatingPillLayout const layout = core::ui::solveFloatingPillLayout(input, pill);
    if (!layout.visible) {
        return;
    }

    std::string const recText =
        recording ? core::ui::formatFloatingPillDuration(recordedTicks) : localizedHudLabel("android.hud.rec", "REC");

    // Context-aware default placement when not manually dragged:
    // - On menus: top-center (symmetric above the title logo, clear of top-right Social button).
    // - In-world: top-right (clear sky, keeping Minecraft's top-center Emote/Chat/Pause buttons unblocked).
    // ImGui applies auto-resize during Begin, before we can read the new width.
    // Keep its right pivot fixed through that frame, including delayed expansion.
    if (layout.shouldAutoAnchor || (inWorld && !pill.userMoved && !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
        float const x = layout.anchorX + (inWorld ? (1.0f - layout.pivotX) * input.measuredWidthPx : 0.0f);
        ImGui::SetNextWindowPos(
            ImVec2(x, layout.anchorY), ImGuiCond_Always, ImVec2(inWorld ? 1.0f : layout.pivotX, layout.pivotY)
        );
    }

    auto const& themeColors = playback::ui::ctx().theme.colors;
    float const pulse =
        (inWorld && recording) ? (0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f)) : 0.0f;
    ImVec4 const winBgCol = (inWorld && recording)
                              ? ImGui::ColorConvertU32ToFloat4(IM_COL32(62, 18, 26, static_cast<int>(205 + 22 * pulse)))
                              : playback::ui::toImVec4(themeColors.glassSurfaceElevated);
    ImVec4 const borderCol =
        (inWorld && recording)
            ? ImGui::ColorConvertU32ToFloat4(IM_COL32(248, 92, 100, static_cast<int>(165 + 75 * pulse)))
            : playback::ui::toImVec4(themeColors.outlineVariant);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(layout.padPx, layout.padPx));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(layout.itemGapPx, layout.itemGapPx));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, layout.outerCornerRadiusPx);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, winBgCol);
    ImGui::PushStyleColor(ImGuiCol_Border, borderCol);

    constexpr ImGuiWindowFlags kPillFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                          | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                          | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
                                          | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize;

    if (ImGui::Begin("##playback_android_pill", nullptr, kPillFlags)) {
        if (pill.collapsed) {
            static bool   sChipDragging = false;
            static ImVec2 sChipDragOrigin{};

            bool const chipClicked = (inWorld && recording) ? playback::ui::button(
                                                                  "##expand_pill",
                                                                  playback::ui::ButtonProps{
                                                                      .label    = recText,
                                                                      .icon     = ICON_VIDEO,
                                                                      .variant  = playback::ui::ButtonVariant::Danger,
                                                                      .size     = core::ui::ButtonSize::Sm,
                                                                      .shape    = core::ui::ShapeRole::Pill,
                                                                      .selected = true,
                                                                      .explicitHeightPx = layout.visualButtonHeightPx,
                                                                  }
                                                              )
                                                            : playback::ui::iconButton(
                                                                  "##expand_pill",
                                                                  inWorld ? ICON_PLAY : ICON_FOLDER_OPEN,
                                                                  playback::ui::ButtonProps{
                                                                      .variant = playback::ui::ButtonVariant::Glass,
                                                                      .size    = core::ui::ButtonSize::Sm,
                                                                      .shape   = core::ui::ShapeRole::Circle,
                                                                      .explicitHeightPx = layout.visualButtonHeightPx,
                                                                  }
                                                              );
            if (ImGui::IsItemActivated()) {
                sChipDragging   = false;
                sChipDragOrigin = ImGui::GetWindowPos();
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                ImVec2 const dragDelta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                float const  slop      = layout.dragSlopPx;
                if (sChipDragging || (dragDelta.x * dragDelta.x + dragDelta.y * dragDelta.y) > (slop * slop)) {
                    sChipDragging  = true;
                    pill.userMoved = true;
                    ImGui::SetWindowPos(
                        ImVec2(sChipDragOrigin.x + dragDelta.x, sChipDragOrigin.y + dragDelta.y),
                        ImGuiCond_Always
                    );
                }
            }
            if (chipClicked) {
                if (!sChipDragging) {
                    if (inWorld) {
                        pill.collapsed = false;
                    } else {
                        submit(Action::Browser);
                    }
                }
                sChipDragging = false;
            } else if (!ImGui::IsItemActive()) {
                sChipDragging = false;
            }
        } else {
            ImVec2 const dragSz     = ImGui::CalcTextSize(ICON_DRAG);
            ImVec2 const dragCursor = ImGui::GetCursorScreenPos();
            float const  scale      = std::max(1.0f, dpiScale);
            ImGui::Dummy(ImVec2(dragSz.x + 2.0f * scale, layout.visualButtonHeightPx));
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(dragCursor.x, dragCursor.y + (layout.visualButtonHeightPx - dragSz.y) * 0.5f),
                playback::ui::toImU32(themeColors.onSurfaceMuted),
                ICON_DRAG
            );
            ImGui::SameLine();

            std::string const replaysLabel = localizedHudLabel("android.hud.replays", "Replays");
            if (playback::ui::button(
                    "##pill_replays",
                    playback::ui::ButtonProps{
                        .label            = replaysLabel,
                        .icon             = ICON_FOLDER_OPEN,
                        .variant          = playback::ui::ButtonVariant::Secondary,
                        .size             = core::ui::ButtonSize::Sm,
                        .shape            = core::ui::ShapeRole::Pill,
                        .explicitHeightPx = layout.visualButtonHeightPx,
                    }
                )) {
                submit(Action::Browser);
            }
            ImGui::SameLine();

            if (inWorld) {
                if (playback::ui::button(
                        "##pill_rec",
                        playback::ui::ButtonProps{
                            .label            = recText,
                            .icon             = ICON_VIDEO,
                            .variant          = playback::ui::ButtonVariant::Danger,
                            .size             = core::ui::ButtonSize::Sm,
                            .shape            = core::ui::ShapeRole::Pill,
                            .selected         = recording,
                            .explicitHeightPx = layout.visualButtonHeightPx,
                        }
                    )) {
                    submit(recording ? Action::Finish : Action::Toggle);
                }
                ImGui::SameLine();
            }

            if (playback::ui::iconButton(
                    "##collapse_pill",
                    ICON_CHEVRONS_LEFT,
                    playback::ui::ButtonProps{
                        .variant          = playback::ui::ButtonVariant::Ghost,
                        .size             = core::ui::ButtonSize::Sm,
                        .shape            = core::ui::ShapeRole::Circle,
                        .explicitHeightPx = layout.visualButtonHeightPx,
                    }
                )) {
                pill.collapsed = true;
            }
        }

        ImVec2                winPos  = ImGui::GetWindowPos();
        ImVec2 const          winSize = ImGui::GetWindowSize();
        core::ui::RectF const clamped =
            core::ui::clampFloatingPillRect(winPos.x, winPos.y, winSize.x, winSize.y, input);
        if (std::abs(clamped.x - winPos.x) > 0.5f || std::abs(clamped.y - winPos.y) > 0.5f) {
            winPos = ImVec2(clamped.x, clamped.y);
            ImGui::SetWindowPos(winPos, ImGuiCond_Always);
        }
        bool const userDragging = !layout.shouldAutoAnchor && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        core::ui::registerFloatingPillPosition(pill, clamped.x, clamped.y, userDragging, layout.dragSlopPx, winSize.x);
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

void drawReplayWorldTransitionToast(int surfaceW, int surfaceH, float dpiScale, std::string const& banner) {
    if (banner.empty() || surfaceW <= 0 || surfaceH <= 0) {
        return;
    }

    float const scale = std::max(1.0f, dpiScale);
    auto const  safe  = AndroidEglOverlay::instance().safeAreaInsets();

    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(surfaceW) * 0.5f, safe.top + 14.0f * scale),
        ImGuiCond_Always,
        ImVec2(0.5f, 0.0f)
    );

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 8.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(18, 22, 30, 220));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(96, 165, 250, 140));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(240, 244, 250, 255));

    constexpr ImGuiWindowFlags kToastFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
        | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs;

    if (ImGui::Begin("##playback_replay_world_toast", nullptr, kToastFlags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(96, 165, 250, 255));
        ImGui::TextUnformatted(ICON_PLAY);
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 8.0f * scale);
        ImGui::TextUnformatted(banner.c_str());
    }
    ImGui::End();

    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(3);
}

void drawEditorUiRecoveryPill(int surfaceW, int surfaceH, float dpiScale) {
    if (surfaceW <= 0 || surfaceH <= 0) {
        return;
    }

    float const scale  = std::max(1.0f, dpiScale);
    auto const  safe   = AndroidEglOverlay::instance().safeAreaInsets();
    float const margin = 10.0f * scale;
    auto const& colors = playback::ui::ctx().theme.colors;

    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(surfaceW) - safe.right - margin, safe.top + margin),
        ImGuiCond_Always,
        ImVec2(1.0f, 0.0f)
    );

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.55f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f * scale, 4.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, playback::ui::toImVec4(colors.glassSurfaceElevated));
    ImGui::PushStyleColor(ImGuiCol_Border, playback::ui::toImVec4(colors.outlineVariant));

    constexpr ImGuiWindowFlags kRecoveryFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                              | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
                                              | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse
                                              | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                              | ImGuiWindowFlags_AlwaysAutoResize;

    if (ImGui::Begin("##playback_editor_ui_recovery", nullptr, kRecoveryFlags)) {
        std::string const label = localizedHudLabel("android.hud.showUi", "UI");
        if (playback::ui::button(
                "##restore_editor_ui",
                playback::ui::ButtonProps{
                    .label            = label,
                    .icon             = ICON_EYE,
                    .variant          = playback::ui::ButtonVariant::Glass,
                    .size             = core::ui::ButtonSize::Sm,
                    .shape            = core::ui::ShapeRole::Pill,
                    .explicitHeightPx = 32.0f * scale,
                }
            )) {
            std::lock_guard lock(hudMutex);
            if (published.showEditorUiRecovery) pendingRestoreEditorUi = true;
        }
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

} // namespace

NativeUiCallbacks makeHudCallbacks() {
    return {
        .onOpenReplays = [] { submit(Action::Browser); },
        .onRecordToggle = [] { submit(Action::Toggle); },
        .onRecordFinish = [] { submit(Action::Finish); },
        .onRecordCancel = [] { submit(Action::Cancel); },
        .querySnapshot = [] {
            NativeUiSnapshot snapshot;
            {
                std::lock_guard lock(hudMutex);
                snapshot = published.native;
            }
            snapshot.touchMovementHidden |=
                exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
            return snapshot;
        },
    };
}

void resetHudOverlay() {
    bool droppedBrowser;
    {
        std::lock_guard lock(hudMutex);
        droppedBrowser = std::find(pending.begin(), pending.end(), Action::Browser) != pending.end();
        pending.clear();
        published = {};
        renderedSurfaces = {};
        wasPauseScreenOpen = false;
        wasNativeMenuOpen = false;
        pendingRestoreEditorUi = false;
    }
    if (droppedBrowser) warnBrowserRejected("HUD reset");
    setKeyRouteFlags(false, false, false);
    visuals::setReplayHudContextActive(false);
}

void updateHudOverlay(Playback& playback, game::SessionState const& session) {
    auto binding = playback.editorBinding();
    if (!binding) return resetHudOverlay();
    auto& recorder = binding->recorder;
    auto* replayer = boundReplayer(*binding);
    auto& context = game::activeContext();
    game::SimulationMode simulation;
    bool replay;
    {
        std::lock_guard lock(context.mutex);
        simulation = context.simulation;
        replay = simulation.isolated || context.mode == game::PacketCaptureMode::ReplayRequests;
    }
    if (replayer) replay = replayer->isActive();
    bool const exportingNow = exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
    bool const blocked = replay || exportingNow;
    visuals::setReplayHudContextActive(blocked);

    std::vector<Action> actions;
    OverlaySurfaces surfaces;
    bool restoreEditorUi = false;
    bool sameGuard;
    bool firstMenuFrame;
    {
        std::lock_guard lock(hudMutex);
        sameGuard = published.guard == session.guard;
        // StartMenu can dispatch before the first HUD snapshot has a session guard.
        firstMenuFrame = !session.inWorld && published.guard == game::WorldGuard{};
        if (sameGuard) {
            surfaces = renderedSurfaces;
            restoreEditorUi = std::exchange(pendingRestoreEditorUi, false);
        } else {
            pendingRestoreEditorUi = false;
        }
        actions.swap(pending);
    }
    if (restoreEditorUi) {
        binding->editorContext.submit({.type = state::EditorActionType::ToggleEditorUi});
    }
    using Dialog = state::recording::RecordDialogKind;
    using core::recording::RecordingCommand;
    using core::recording::RecordingDialogAction;
    for (auto action : actions) {
        if (action == Action::Browser) {
            if (blocked) warnBrowserRejected("replay or export active");
            else if (!sameGuard && !firstMenuFrame) warnBrowserRejected("session changed");
            else if (binding->recordingVm.isDialogVisible()) warnBrowserRejected("recording dialog open");
            else binding->editorContext.submit({.type = state::EditorActionType::OpenReplayBrowser});
        } else if (sameGuard && !blocked && session.inWorld && !binding->recordingVm.isDialogVisible()) {
            RecordingCommand command;
            switch (action) {
            case Action::Toggle: command = RecordingCommand::Toggle; break;
            case Action::Finish: command = RecordingCommand::Finish; break;
            case Action::Cancel: command = RecordingCommand::Cancel; break;
            default: continue;
            }
            bool const wasActive = action == Action::Toggle && recorder.isActive();
            auto const result = core::recording::executeRecordingCommand(
                recorder, command, {.dialogsAvailable = true, .openPendingSaveOnToggle = true}
            );
            if (result.dialog == RecordingDialogAction::SaveName) {
                binding->recordingVm.openDialog(Dialog::SaveName);
            } else if (result.dialog == RecordingDialogAction::ConfirmCancel) {
                binding->recordingVm.openDialog(Dialog::ConfirmCancel);
            } else if (action == Action::Toggle && !wasActive && !result.succeeded) {
                auto const& error = result.error;
                playback::log::warn(context, "Android record start failed: {}", error);
                filePickerOverlay().showToast(
                    error.empty() ? localizedHudLabel("android.hud.recordStartFailed", "Failed to start recording")
                                  : error
                );
            }
        }
    }

    HudFrame frame;
    frame.guard = session.guard;
    frame.inWorld = session.inWorld;
    // Only the game thread reads the live recording dialog state.
    frame.dialogVisible = binding->recordingVm.isDialogVisible();
    auto const snap = binding->editorContext.snapshot();
    frame.browserVisible = snap.browser.visible;
    if (replayer) frame.banner = replayer->replayWorldStatusBanner();
    else if (simulation.isolated && !simulation.joined)
        frame.banner = localizedHudLabel("android.hud.openingReplay", "Opening replay world...");
    auto&                  runtime   = AndroidGameRuntime::instance();
    std::string_view const topScreen = session.screenName;
    bool                   prevNativeMenu = false;
    {
        std::lock_guard lock(hudMutex);
        prevNativeMenu = wasNativeMenuOpen;
    }
    bool const nativeMenuOpen = core::ui::evaluateNativeMenuOpen({
        .inWorld             = session.inWorld,
        .browserVisible      = snap.browser.visible,
        .recordDialogVisible = frame.dialogVisible,
        .screenOpen          = session.screenOpen,
        .screenName          = topScreen,
        .scheduledPopCount   = session.scheduledPopCount,
        .prevNativeMenuOpen  = prevNativeMenu,
    });
    bool const pauseScreenOpen = replay && session.inWorld && topScreen == "pause_screen";
    bool pauseEdge = false;
    {
        std::lock_guard lock(hudMutex);
        pauseEdge = pauseScreenOpen && !wasPauseScreenOpen && !exportingNow;
        wasPauseScreenOpen = pauseScreenOpen;
        wasNativeMenuOpen  = nativeMenuOpen;
    }
    if (pauseEdge && replayer && !replayer->isPaused()) {
        (void)replayer->setPaused(true);
    }
    bool const editorVisible = blocked ? simulation.joined : snap.editorVisible;
    bool const nonSpectatorMode =
        editorVisible && session.inWorld && session.playerAvailable && session.gameType >= 0 && session.gameType != 6;
    auto const decision = core::ui::evaluateOverlayFramePolicy({
        .allowUi             = true,
        .transitioning       = false,
        .browserVisible      = snap.browser.visible,
        .editorVisible       = editorVisible,
        .exportActive        = exportingNow,
        .forceExportOverlay  = exportingNow,
        .recordDialogVisible = frame.dialogVisible,
        .modalOpen           = surfaces.modalOpen,
        .expandedSheetOpen   = surfaces.expandedSheetOpen,
        .previewCameraActive = !snap.paused && !snap.previewFreeView && snap.timelinePreviewActive,
        .followActive        = context.presentationGuard == session.guard && context.presentation.observer.followActive,
        .nativeMenuOpen      = nativeMenuOpen,
        .editorUiHidden      = replay && snap.editorVisible && snap.editorUiHidden,
        .nonSpectatorMode    = nonSpectatorMode,
    });
    frame.consumeAllInput = decision.consumeAllInput;
    frame.nativeMenuOpen = nativeMenuOpen;
    frame.exportingNow = exportingNow;
    frame.replayOrExportActive = blocked;
    frame.baseSuppressEditorDraw = decision.editorUiHiddenYield || decision.nonSpectatorYield;
    frame.baseShowEditorUiRecovery =
        decision.editorUiHiddenYield && !decision.nonSpectatorYield && !exportingNow;
    frame.suppressEditorDraw =
        decision.nativeMenuYield || frame.baseSuppressEditorDraw;
    frame.showEditorUiRecovery =
        frame.baseShowEditorUiRecovery && !nativeMenuOpen;
    bool const editorConsumesEscape =
        !nativeMenuOpen && (surfaces.modalOpen || frame.dialogVisible || decision.browserOpen);
    setKeyRouteFlags(editorConsumesEscape, exportingNow, nativeMenuOpen);
    static bool                              packPresent = false;
    static bool                              checkedPackOnce = false;
    static bool                              packCheckWasInWorld = false;
    static decltype(session.guard.sessionId) lastPackCheckSession = 0;
    static std::atomic<bool>                 loggedPackMissing{false};
    static std::atomic<bool>                 loggedPauseUiMissing{false};
    if (!packPresent
        && (!checkedPackOnce
            || (session.inWorld && (!packCheckWasInWorld || session.guard.sessionId != lastPackCheckSession)))) {
        auto const root = game::modDirectory();
        std::error_code ec;
        packPresent = !root.empty() && std::filesystem::is_regular_file(
            root / "resources/minecraft_resource_packs/playback-ui/manifest.json", ec
        );
        checkedPackOnce = true;
        packCheckWasInWorld = session.inWorld;
        lastPackCheckSession = session.guard.sessionId;
        if (!packPresent && !loggedPackMissing.exchange(true, std::memory_order_acq_rel)) {
            playback::log::warn(
                context,
                "AndroidHudOverlay: playback-ui resource pack manifest missing; enabling fallback pill"
            );
        }
    }
    bool const pauseUiMissing = runtime.isPauseUiMissingAfterOpen();
    if (pauseUiMissing && !loggedPauseUiMissing.exchange(true, std::memory_order_acq_rel)) {
        playback::log::warn(
            context,
            "AndroidHudOverlay: PauseScreenController opened without #playback_record_controls_visible binding; enabling in-world fallback pill"
        );
    }
    bool const nativeUiAvailable = packPresent
                                && (session.inWorld ? runtime.isNativeUiHooked() && !pauseUiMissing
                                                    : mc::isStartMenuNativeUiHooked());
    bool const thumbnailPending = recorder.isThumbnailPending();
    frame.showPill = core::ui::fallbackPillAllowed({
        .nativeUiAvailable     = nativeUiAvailable,
        .recordControlsEnabled = !session.inWorld || runtime.isRecordControlsEnabled(),
        .blocked               = blocked,
        .browserOpen           = snap.browser.visible,
        .editorOpen            = editorVisible,
        .loadingScreenVisible  = session.loadingScreenVisible,
        .dialogVisible         = frame.dialogVisible,
        .thumbnailPending      = thumbnailPending,
    });
    using Element = visuals::HudElement;
    frame.native = core::ui::buildRecordingHudSnapshot({
        .replayOrExportActive = blocked,
        .recordingActive = recorder.isActive(),
        .recordingPaused = recorder.isPaused(),
        .indicatorPos = indicatorPosition(),
        .recordedTicks = recorder.recordedTicks(),
        .thumbnailPending = thumbnailPending,
        .pausedLabel = localizedHudLabel("playback.recordControls.paused", "Paused"),
        .recordingLabel = localizedHudLabel("playback.recordControls.recording", "Recording"),
        .wholeHudHidden = visuals::isWholeHudHiddenNow(),
        .chatHidden = visuals::isHudElementHiddenNow(Element::Chat),
        .bossBarHidden = visuals::isHudElementHiddenNow(Element::BossBar),
        .titleHidden = visuals::isHudElementHiddenNow(Element::Title),
        .scoreboardHidden = visuals::isHudElementHiddenNow(Element::Scoreboard),
        .actionBarHidden = visuals::isHudElementHiddenNow(Element::ActionBar),
        .touchMovementHidden = decision.hideNativeTouchMovement,
    });
    std::lock_guard lock(hudMutex);
    published = std::move(frame);
}

void refreshHudOverlayScreenSuppression(
    bool             inWorld,
    std::string_view topScreen,
    bool             screenOpen,
    int32_t          scheduledPopCount,
    uint64_t         sessionId
) {
    bool updateKeyRoute = false;
    bool editorConsumesEscape = false;
    bool exportingNow = false;
    bool nextNativeMenu = false;
    {
        std::lock_guard lock(hudMutex);
        if (published.guard.sessionId != sessionId) return;
        nextNativeMenu = core::ui::evaluateNativeMenuOpen({
            .inWorld             = inWorld,
            .browserVisible      = published.browserVisible,
            .recordDialogVisible = published.dialogVisible,
            .screenOpen          = screenOpen,
            .screenName          = topScreen,
            .scheduledPopCount   = scheduledPopCount,
            .prevNativeMenuOpen  = wasNativeMenuOpen,
        });
        wasNativeMenuOpen = nextNativeMenu;
        published.inWorld = inWorld;
        published.nativeMenuOpen = nextNativeMenu;
        published.suppressEditorDraw =
            (nextNativeMenu && !published.exportingNow) || published.baseSuppressEditorDraw;
        published.showEditorUiRecovery = published.baseShowEditorUiRecovery && !nextNativeMenu;
        if (nextNativeMenu && !published.exportingNow) {
            published.consumeAllInput = false;
        }
        updateKeyRoute = true;
        exportingNow = published.exportingNow;
        editorConsumesEscape = !nextNativeMenu
                            && (renderedSurfaces.modalOpen || published.dialogVisible
                                || (published.browserVisible && !published.suppressEditorDraw));
    }
    if (updateKeyRoute) {
        setKeyRouteFlags(editorConsumesEscape, exportingNow, nextNativeMenu);
    }
}

bool suppressHudOverlayForNativeMenu() {
    auto const sessionId = AndroidGameRuntime::instance().worldSessionId();
    std::lock_guard lock(hudMutex);
    return published.inWorld && published.nativeMenuOpen && !published.exportingNow
        && published.guard.sessionId == sessionId;
}

bool suppressOverlayForGameScreen() {
    auto const& runtime = AndroidGameRuntime::instance();
    if (!runtime.isInWorld()) return false;
    uint8_t const flags = runtime.topScreenFlags();
    bool const nonHudFlag = (flags & AndroidGameRuntime::kTopScreenFlagNonHud) != 0;
    if (exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive()) return false;

    auto const sessionId = runtime.worldSessionId();
    std::lock_guard lock(hudMutex);
    if (!nonHudFlag && !(published.nativeMenuOpen && published.guard.sessionId == sessionId)) return false;
    if (published.guard.sessionId != sessionId) return true;
    if (published.dialogVisible || published.browserVisible) return false;
    return true;
}

bool suppressEditorOverlayForPolicy() {
    std::lock_guard lock(hudMutex);
    return published.suppressEditorDraw;
}

void drawHudOverlay(int width, int height, float scale) {
    HudFrame frame;
    {
        std::lock_guard lock(hudMutex);
        frame = published;
    }
    bool const hideForNativeMenu = frame.inWorld && frame.nativeMenuOpen && !frame.exportingNow;
    if (hideForNativeMenu) return;
    if (!frame.banner.empty()) {
        drawReplayWorldTransitionToast(width, height, scale, frame.banner);
    } else if (frame.showPill && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
        static core::ui::FloatingPillState pill;
        drawFloatingGlassPill(width, height, scale, core::ui::isRecordingActiveState(frame.native.recordState),
                              frame.native.recordedTicks, frame.inWorld, pill);
    }
    if (frame.showEditorUiRecovery && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
        drawEditorUiRecoveryPill(width, height, scale);
    }
}

bool isOverlayModalActive() noexcept {
    std::lock_guard lock(hudMutex);
    return renderedSurfaces.modalOpen || published.consumeAllInput;
}

std::vector<core::ui::RectF> collectOverlayHitRects() {
    std::vector<core::ui::RectF> hitRects;
    OverlaySurfaces surfaces;
    if (ImGuiContext const* g = GImGui) {
        surfaces.modalOpen = filePickerOverlay().isOpen() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
        hitRects.reserve(static_cast<size_t>(g->Windows.Size) + 1u);
        for (ImGuiWindow const* win : g->Windows) {
            // Before EndFrame the implicit Debug window is still active over the native joystick.
            if (!win || !win->Active || win->Hidden || win->SkipItems || win->IsFallbackWindow || win->Collapsed) {
                continue;
            }
            // Keep custom overlays that draw directly without submitting widgets.
            if (!win->WriteAccessed && (!win->DrawList || win->DrawList->VtxBuffer.empty())) {
                continue;
            }
            if (win->Size.x <= 0.0f || win->Size.y <= 0.0f) {
                continue;
            }
            if ((win->Flags & (ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_Tooltip)) != 0) {
                continue;
            }
            std::string_view const name = win->Name ? std::string_view(win->Name) : std::string_view{};
            if (name == "##CompactMenuModal" || name == "##CompactTickInputBar") surfaces.modalOpen = true;
            if (name == "##CompactMultiTrackSheet") surfaces.expandedSheetOpen = true;
            if (name == "##CompactViewport" || name == "##CompactViewportPanel" || name == "##ViewportPanel"
                || name == "##MaximizedViewport") {
                continue;
            }
            if ((win->Flags & ImGuiWindowFlags_ChildWindow) != 0
                && name.find("##ViewportToolbar") == std::string_view::npos) {
                continue;
            }
            hitRects.push_back(core::ui::RectF{win->Pos.x, win->Pos.y, win->Size.x, win->Size.y});
        }
    }
    std::lock_guard lock(hudMutex);
    renderedSurfaces = surfaces;
    return hitRects;
}

} // namespace playback::platform::android
