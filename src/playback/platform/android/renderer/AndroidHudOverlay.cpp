#include "playback/platform/android/renderer/AndroidHudOverlay.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/state/EditorController.h"
#include "playback/state/recording/RecordingViewModel.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace playback::platform::android {

std::string localizedHudLabel(char const* key, char const* fallback) {
    std::string text = i18n::tr(key);
    if (text.empty() || text == key) {
        return fallback;
    }
    return text;
}

void drawFloatingGlassPill(
    int                                   surfaceW,
    int                                   surfaceH,
    float                                 dpiScale,
    bool                                  recording,
    int                                   recordedTicks,
    bool                                  inWorld,
    core::ui::FloatingPillState&          pill,
    core::recording::RecordingEngine&     recordingEngine,
    core::replay::ReplayEngine&           replaySession,
    state::EditorController&              controller,
    state::recording::RecordingViewModel& recordingVm
) {
    core::ui::FloatingPillInput const input{
        .surfaceW      = surfaceW,
        .surfaceH      = surfaceH,
        .dpiScale      = dpiScale,
        .safeArea      = AndroidEglOverlay::instance().safeAreaInsets(),
        .inWorld       = inWorld,
        .recording     = recording,
        .recordedTicks = recordedTicks,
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
    ImGui::SetNextWindowPos(
        ImVec2(layout.anchorX, layout.anchorY),
        layout.shouldAutoAnchor ? ImGuiCond_Always : ImGuiCond_FirstUseEver,
        ImVec2(layout.pivotX, layout.pivotY)
    );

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
                        controller.openBrowser();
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
                controller.openBrowser();
            }
            ImGui::SameLine();

            if (inWorld) {
                std::string const editorLabel = localizedHudLabel("android.hud.editor", "Editor");
                if (playback::ui::button(
                        "##pill_editor",
                        playback::ui::ButtonProps{
                            .label            = editorLabel,
                            .icon             = ICON_PLAY,
                            .variant          = playback::ui::ButtonVariant::Primary,
                            .size             = core::ui::ButtonSize::Sm,
                            .shape            = core::ui::ShapeRole::Pill,
                            .explicitHeightPx = layout.visualButtonHeightPx,
                        }
                    )) {
                    controller.closeBrowser();
                    replaySession.enterLiveSession();
                }
                ImGui::SameLine();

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
                    if (recording) {
                        if (recordingEngine.finishToPending()) {
                            recordingVm.openDialog(state::recording::RecordDialogKind::SaveName);
                        }
                    } else {
                        (void)recordingEngine.startRecording();
                    }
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
        core::ui::registerFloatingPillPosition(pill, clamped.x, clamped.y, userDragging, layout.dragSlopPx);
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

std::vector<core::ui::RectF> collectOverlayHitRects(app::ActiveUiSurface active, app::PlaybackUiHost const& uiHost) {
    std::vector<core::ui::RectF> hitRects;
    if (ImGuiContext const* g = GImGui) {
        hitRects.reserve(static_cast<size_t>(g->Windows.Size) + 1u);
        for (ImGuiWindow const* win : g->Windows) {
            if (!win || !win->WasActive || win->Hidden || win->SkipItems) {
                continue;
            }
            if (win->Size.x <= 0.0f || win->Size.y <= 0.0f) {
                continue;
            }
            if ((win->Flags & (ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_Tooltip)) != 0) {
                continue;
            }
            std::string_view const name = win->Name ? std::string_view(win->Name) : std::string_view{};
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
    if (active == app::ActiveUiSurface::Editor) {
        if (auto const ovRect = uiHost.viewportOverlayRect(); ovRect.GetWidth() > 0.0f && ovRect.GetHeight() > 0.0f) {
            hitRects.push_back(core::ui::RectF{ovRect.min.x, ovRect.min.y, ovRect.GetWidth(), ovRect.GetHeight()});
        }
    }
    return hitRects;
}

} // namespace playback::platform::android
