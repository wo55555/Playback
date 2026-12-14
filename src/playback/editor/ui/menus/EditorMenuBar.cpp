#include "EditorMenuBar.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/editor/ui/components/PlayerPicker.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/TimeUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;

using namespace playback::i18n::literals;

namespace {

void sectionHeader(char const* label, float top = 10.0f) {
    ImGui::Dummy({0.0f, top * metrics::scale()});
    ImGui::TextDisabled("%s", label);
    ImVec2 const min   = ImGui::GetItemRectMin();
    float const  y     = ImGui::GetItemRectMax().y + 3.0f * metrics::scale();
    float const  right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    ImGui::GetWindowDrawList()->AddLine({min.x, y}, {right, y}, theme::kBorder);
    ImGui::Dummy({0.0f, 1.0f * metrics::scale()});
}

void shortcutRow(std::string const& keys, std::string const& description) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextDisabled("%s", keys.c_str());
    ImGui::TableSetColumnIndex(1);
    // Only wraps once the dialog is narrower than its text, i.e. on a viewport too narrow for the sheet.
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(description.c_str());
    ImGui::PopTextWrapPos();
}

std::string shortcutPair(input::EditorKeybind first, input::EditorKeybind second) {
    return input::KeyMap::displayString(first) + " / " + input::KeyMap::displayString(second);
}

struct ShortcutGroup {
    std::string                                      title;
    std::vector<std::pair<std::string, std::string>> rows; // keys, description
};

[[nodiscard]] std::vector<ShortcutGroup> shortcutGroups() {
    using input::EditorKeybind;
    auto const key = [](EditorKeybind bind) { return input::KeyMap::displayString(bind); };
    return {
        {"playback.refactorEditor.shortcuts.playback"_tr(),
         {
             {key(EditorKeybind::TogglePlayback), "playback.refactorEditor.shortcuts.playPause"_tr()},
             {shortcutPair(EditorKeybind::JumpStart, EditorKeybind::JumpEnd),
              "playback.refactorEditor.shortcuts.jumpEdges"_tr()},
             {shortcutPair(EditorKeybind::SeekSecondLeft, EditorKeybind::SeekSecondRight),
              "playback.refactorEditor.shortcuts.seekSeconds"_tr()},
             {shortcutPair(EditorKeybind::SeekTickLeft, EditorKeybind::SeekTickRight),
              "playback.refactorEditor.shortcuts.seekTicks"_tr()},
             {shortcutPair(EditorKeybind::PreviousEditPoint, EditorKeybind::NextEditPoint),
              "playback.refactorEditor.shortcuts.editPoints"_tr()},
             {shortcutPair(EditorKeybind::DecreaseSpeed, EditorKeybind::IncreaseSpeed),
              "playback.refactorEditor.shortcuts.speed"_tr()},
             {"Shift", "playback.refactorEditor.shortcuts.stopFollow"_tr()},
             {"F5", "playback.refactorEditor.shortcuts.togglePerspective"_tr()},
         }},
        {"playback.refactorEditor.shortcuts.editing"_tr(),
         {
             {shortcutPair(EditorKeybind::Undo, EditorKeybind::Redo),
              "playback.refactorEditor.shortcuts.undoRedo"_tr()},
             {key(EditorKeybind::SaveProject), "playback.refactorEditor.shortcuts.saveProject"_tr()},
             {key(EditorKeybind::AddKeyframe), "playback.refactorEditor.shortcuts.keyframe"_tr()},
             {key(EditorKeybind::AddCameraTrack), "playback.refactorEditor.shortcuts.addCamera"_tr()},
             {key(EditorKeybind::SelectTool) + " / " + key(EditorKeybind::RazorTool) + " / "
                  + key(EditorKeybind::PenTool),
              "playback.refactorEditor.shortcuts.tools"_tr()},
             {key(EditorKeybind::BoxSelectTool), "playback.refactorEditor.shortcuts.boxSelect"_tr()},
             {key(EditorKeybind::SplitClip), "playback.refactorEditor.shortcuts.splitClip"_tr()},
             {shortcutPair(EditorKeybind::TrimClipInToPlayhead, EditorKeybind::TrimClipOutToPlayhead),
              "playback.refactorEditor.shortcuts.trimClip"_tr()},
             {key(EditorKeybind::ToggleClipExport), "playback.refactorEditor.shortcuts.toggleClipExport"_tr()},
             {key(EditorKeybind::DeleteSelection), "playback.refactorEditor.shortcuts.delete"_tr()},
             {key(EditorKeybind::SelectAll), "playback.refactorEditor.shortcuts.selectAll"_tr()},
             {key(EditorKeybind::ClearSelection), "playback.refactorEditor.shortcuts.clearSelection"_tr()},
             {shortcutPair(EditorKeybind::Copy, EditorKeybind::Paste),
              "playback.refactorEditor.shortcuts.copyPaste"_tr()},
             {"Shift+Drag", "playback.refactorEditor.shortcuts.shiftSnap"_tr()},
             {key(EditorKeybind::InsertMarker), "playback.refactorEditor.shortcuts.insertMarker"_tr()},
             {shortcutPair(EditorKeybind::PreviousMarker, EditorKeybind::NextMarker),
              "playback.refactorEditor.shortcuts.markers"_tr()},
             {shortcutPair(EditorKeybind::ZoomOutTimeline, EditorKeybind::ZoomInTimeline),
              "playback.refactorEditor.shortcuts.zoom"_tr()},
             {"Alt+Wheel", "playback.refactorEditor.shortcuts.zoomWheel"_tr()},
             {key(EditorKeybind::ResetTimelineZoom), "playback.refactorEditor.shortcuts.zoomReset"_tr()},
             {shortcutPair(EditorKeybind::MarkExportIn, EditorKeybind::MarkExportOut),
              "playback.refactorEditor.shortcuts.exportRange"_tr()},
             {shortcutPair(EditorKeybind::JumpExportIn, EditorKeybind::JumpExportOut),
              "playback.refactorEditor.shortcuts.jumpExportRange"_tr()},
             {key(EditorKeybind::ClearExportRange), "playback.refactorEditor.shortcuts.clearExportRange"_tr()},
         }},
        {"playback.refactorEditor.shortcuts.application"_tr(),
         {
             {key(EditorKeybind::OpenExport), "playback.refactorEditor.shortcuts.export"_tr()},
             {key(EditorKeybind::ToggleViewportMaximized), "playback.refactorEditor.shortcuts.viewport"_tr()},
             {shortcutPair(EditorKeybind::DecreaseUiScale, EditorKeybind::IncreaseUiScale),
              "playback.refactorEditor.shortcuts.uiScale"_tr()},
             {key(EditorKeybind::ResetUiScale), "playback.refactorEditor.shortcuts.uiScaleReset"_tr()},
         }},
    };
}

// One column of the shortcut sheet. Its groups share a key column, so every description starts on the same edge.
struct ShortcutColumn {
    std::vector<size_t> groups; // indices into shortcutGroups()
    float               keyWidth{};
    float               width{};
    float               height{};
};

// Font size of a popup opened from the menu bar: the bar's own window runs a size up, and popups do not inherit that.
[[nodiscard]] float popupFontSize() {
    ImGuiStyle const& style = ImGui::GetStyle();
    // ImGui rounds the final size to whole pixels; measuring at the unrounded size comes out a few pixels short.
    return std::max(1.0f, std::floor(style.FontSizeBase * style.FontScaleMain * style.FontScaleDpi + 0.5f));
}

void submitFollow(EditorFrameContext const& ctx, std::string choice) {
    EditorAction action{EditorActionType::SetFollowRecordedPlayer};
    action.value = true;
    action.id    = std::move(choice);
    ctx.submitAction(std::move(action));
}

[[nodiscard]] std::string projectDisplayName(std::string const& projectFile) {
    if (projectFile.empty()) return {};
    size_t const slash = projectFile.find_last_of("/\\");
    return slash == std::string::npos ? projectFile : projectFile.substr(slash + 1);
}

void drawCameraSelector(EditorFrameContext const& ctx) {
    auto const& state   = ctx.state;
    auto const  project = state.project;
    bool const  enabled =
        project != nullptr && state.editorVisible && !exporting::isExportActive(state.exportStatus.state);

    bool const                                 following      = state.followingRecordedPlayer;
    state::editing::model::CameraEntity const* selectedCamera = nullptr;
    if (auto const* selCam = project ? ctx.selection.getAs<state::editing::model::SelectedCamera>() : nullptr;
        selCam && !selCam->cameraId.empty()) {
        auto const it = std::ranges::find(project->cameras, selCam->cameraId, &state::editing::model::CameraEntity::id);
        if (it != project->cameras.end()) selectedCamera = &*it;
    }
    state::editing::model::CameraEntity const* activeCamera = nullptr;
    if (!following && !state.previewFreeView && project && !state.activeCameraId.empty()) {
        auto const it =
            std::ranges::find(project->cameras, state.activeCameraId, &state::editing::model::CameraEntity::id);
        if (it != project->cameras.end()) activeCamera = &*it;
    }

    std::string                                cameraLabel = "playback.refactorEditor.viewport.freeCamera"_tr();
    state::editing::model::CameraEntity const* chipCamera  = activeCamera;
    if (activeCamera) {
        cameraLabel = activeCamera->name;
    } else if (following) {
        auto const subject = playerSubjectLabel(
            state.replayPlayers,
            state.replayEntities,
            state.replaySubjectChoice,
            state.replaySubjectLabel
        );
        cameraLabel = state.followThirdPerson ? "playback.refactorEditor.viewport.followSubjectThird"_tr(subject)
                                              : "playback.refactorEditor.viewport.followSubject"_tr(subject);
    } else if (selectedCamera && !state.previewFreeView) {
        chipCamera  = selectedCamera;
        cameraLabel = selectedCamera->name;
    }

    float const scale     = metrics::scale();
    float const maxLabelW = 160.0f * scale;
    float const padX      = std::round(8.0f * scale);
    float const iconW     = ImGui::CalcTextSize(ICON_CAMERA).x;
    float const caretW    = ImGui::CalcTextSize(ICON_CHEVRON_DOWN).x;
    float const gap       = metrics::iconTextGap();
    float const textW     = std::min(maxLabelW, ImGui::CalcTextSize(cameraLabel.c_str()).x);
    float const buttonW   = padX * 2.0f + iconW + gap + textW + gap + caretW;
    float const barH      = ImGui::GetWindowHeight();
    float const buttonH   = std::max(ImGui::GetFrameHeight(), barH - 6.0f * scale);
    float const cursorY   = std::round((barH - buttonH) * 0.5f);

    ImGui::SetCursorPosY(cursorY);
    ImGui::BeginDisabled(!enabled);
    bool const   clicked = ImGui::InvisibleButton("##menubar-camera-selector", {buttonW, buttonH});
    ImVec2 const itemMin = ImGui::GetItemRectMin();
    ImVec2 const itemMax = ImGui::GetItemRectMax();
    bool const   hovered = ImGui::IsItemHovered();
    bool const   held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImDrawList* const dl = ImGui::GetWindowDrawList();
    ImU32 const       bgCol =
        !enabled ? theme::kSurfaceRaised
                       : (held ? theme::kSurfaceActive : (hovered ? theme::kSurfaceHover : theme::kSurfaceInteractive));
    ImU32 const borderCol = hovered && enabled ? theme::kBorderStrong : theme::kBorderSubtle;
    float const rounding  = std::round(4.0f * scale);
    dl->AddRectFilled(itemMin, itemMax, bgCol, rounding);
    dl->AddRect(itemMin, itemMax, borderCol, rounding);

    ImU32 const textCol = enabled ? theme::kText : theme::kTextDim;
    float const textY   = std::round(itemMin.y + (buttonH - ImGui::GetTextLineHeight()) * 0.5f);
    float       x       = itemMin.x + padX;
    dl->AddText({x, textY}, textCol, ICON_CAMERA);
    x += iconW + gap;
    ImVec2 const labelClipMax{x + textW, itemMax.y};
    dl->PushClipRect({x, itemMin.y}, labelClipMax, true);
    dl->AddText({x, textY}, textCol, cameraLabel.c_str());
    dl->PopClipRect();
    x += textW + gap;
    dl->AddText({x, textY}, theme::kTextSecondary, ICON_CHEVRON_DOWN);

    if (enabled) {
        std::string const tooltip = "playback.refactorEditor.viewport.cameraTooltip"_tr();
        widgets::itemTooltip(tooltip.c_str());
    } else {
        std::string const tooltip = "playback.refactorEditor.viewport.cameraDisabled"_tr();
        widgets::itemTooltip(tooltip.c_str());
    }

    if (clicked && enabled) {
        widgets::openAnchoredPopup("##menubar-camera-menu", itemMin, itemMax);
    }

    bool openPlayerPicker = false;
    if (widgets::beginAnchoredPopup("##menubar-camera-menu")) {
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.freeCamera"_tr().c_str(),
                nullptr,
                !chipCamera && !following
            )) {
            ctx.selection.clear();
            ctx.submitAction({EditorActionType::ClearPreviewCamera});
        }
        if (project && !project->cameras.empty()) ImGui::Separator();
        if (project) {
            for (auto const& camera : project->cameras) {
                bool const        current = !following && chipCamera && chipCamera->id == camera.id;
                std::string const label   = camera.name + "##menubar-cam-" + camera.id;
                if (ImGui::MenuItem(label.c_str(), nullptr, current)) {
                    ctx.selection.select(state::editing::model::SelectedCamera{camera.id});
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = camera.id;
                    ctx.submitAction(std::move(action));
                }
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.teleportToPlayer"_tr().c_str(),
                nullptr,
                false,
                state.replayVisible
            )) {
            ctx.submitAction({EditorActionType::TeleportToRecordedPlayer});
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.followTarget"_tr().c_str(),
                nullptr,
                following,
                state.replayVisible
            )) {
            ImGui::CloseCurrentPopup();
            openPlayerPicker = true;
        }
        std::string const perspectiveShortcut =
            input::KeyMap::displayString(input::EditorKeybind::ToggleFollowPerspective);
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.firstPerson"_tr().c_str(),
                perspectiveShortcut.c_str(),
                following && !state.followThirdPerson,
                state.replayVisible
            )) {
            if (!following) submitFollow(ctx, state.replaySubjectChoice);
            EditorAction action{EditorActionType::SetFollowThirdPerson};
            action.value = false;
            ctx.submitAction(std::move(action));
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.thirdPerson"_tr().c_str(),
                perspectiveShortcut.c_str(),
                following && state.followThirdPerson,
                state.replayVisible
            )) {
            if (!following) submitFollow(ctx, state.replaySubjectChoice);
            EditorAction action{EditorActionType::SetFollowThirdPerson};
            action.value = true;
            ctx.submitAction(std::move(action));
        }
        widgets::endAnchoredPopup();
    }
    if (openPlayerPicker) widgets::openAnchoredPopup("##menubar-player-picker", itemMin, itemMax);
    PlayerPickerResult playerPick;
    if (drawPlayerPicker(
            "##menubar-player-picker",
            PlayerPickerMode::Follow,
            state.replayPlayers,
            state.replayEntities,
            state.replaySubjectChoice,
            following,
            playerPick,
            false,
            state.replaySubjectLabel
        )) {
        EditorAction action{EditorActionType::SetFollowRecordedPlayer};
        if (playerPick.stop) action.value = false;
        else {
            action.value = true;
            action.id    = std::move(playerPick.uuid);
        }
        ctx.submitAction(std::move(action));
    }
}

} // namespace

void EditorMenuBar::draw(EditorFrameContext const& ctx) {
    drawMenus(ctx);
    drawShortcutDialog();
}

void EditorMenuBar::drawMenus(EditorFrameContext const& ctx) {
    auto const& state          = ctx.state;
    auto const& capabilities   = state.capabilities;
    auto const  exportActive   = exporting::isExportActive(state.exportStatus.state);
    auto const  exportShortcut = input::KeyMap::displayString(input::EditorKeybind::OpenExport);
    auto const  undoShortcut   = input::KeyMap::displayString(input::EditorKeybind::Undo);
    auto const  redoShortcut   = input::KeyMap::displayString(input::EditorKeybind::Redo);
    auto const  deleteShortcut = input::KeyMap::displayString(input::EditorKeybind::DeleteSelection);
    auto const  saveShortcut   = input::KeyMap::displayString(input::EditorKeybind::SaveProject);
    if (ImGui::BeginMenuBar()) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0f * metrics::scale(), ImGui::GetStyle().ItemSpacing.y});
        if (widgets::beginMenu("playback.refactorEditor.menu.file"_tr().c_str())) {
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.saveProject"_tr().c_str(),
                    saveShortcut.c_str(),
                    false,
                    state.editorVisible && !exportActive
                )) {
                ctx.submitAction({EditorActionType::SaveProject});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.reloadProject"_tr().c_str(),
                    nullptr,
                    false,
                    state.editorVisible && !exportActive && !state.persistence.projectFile.empty()
                )) {
                ctx.submitAction({EditorActionType::LoadProject});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.exportEllipsis"_tr().c_str(),
                    exportShortcut.c_str(),
                    false,
                    capabilities.videoExport && !exportActive && state.totalTicks > 0
                )) {
                ctx.dispatch(state::editor::actions::OpenExportDialog{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.export.recentResult"_tr().c_str(),
                    nullptr,
                    false,
                    ctx.ui.exportUi.hasLastCompletedExport
                )) {
                ctx.dispatch(state::editor::actions::OpenExportReceiptModal{});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.exit"_tr().c_str(),
                    "playback.refactorEditor.menu.exitShortcut"_tr().c_str()
                )) {
                ctx.submitAction({playback::state::EditorActionType::StopReplay});
            }
            widgets::endMenu();
        }

        if (widgets::beginMenu("playback.refactorEditor.menu.edit"_tr().c_str())) {
            std::string const undoText =
                (state.canUndo && !state.undoLabel.empty())
                    ? ("playback.refactorEditor.menu.undoAction"_tr(translateHistoryLabel(state.undoLabel))
                       + "###menu-undo")
                    : ("playback.refactorEditor.menu.undo"_tr() + "###menu-undo");
            if (ImGui::MenuItem(undoText.c_str(), undoShortcut.c_str(), false, state.canUndo && !exportActive)) {
                ctx.dispatch(state::editor::actions::Undo{});
            }
            std::string const redoText =
                (state.canRedo && !state.redoLabel.empty())
                    ? ("playback.refactorEditor.menu.redoAction"_tr(translateHistoryLabel(state.redoLabel))
                       + "###menu-redo")
                    : ("playback.refactorEditor.menu.redo"_tr() + "###menu-redo");
            if (ImGui::MenuItem(redoText.c_str(), redoShortcut.c_str(), false, state.canRedo && !exportActive)) {
                ctx.dispatch(state::editor::actions::Redo{});
            }
            if (widgets::beginMenu("playback.refactorEditor.menu.history"_tr().c_str())) {
                if ((!state.canUndo && !state.canRedo) || (state.undoHistory.empty() && state.redoHistory.empty())) {
                    ImGui::MenuItem("playback.refactorEditor.menu.historyEmpty"_tr().c_str(), nullptr, false, false);
                } else {
                    if (!state.undoHistory.empty()) {
                        ImGui::MenuItem(
                            "playback.refactorEditor.menu.historyUndoSection"_tr(state.undoCount).c_str(),
                            nullptr,
                            false,
                            false
                        );
                        for (std::size_t i = 0; i < state.undoHistory.size(); ++i) {
                            std::string const itemLabel = std::to_string(i + 1) + ". "
                                                        + translateHistoryLabel(state.undoHistory[i])
                                                        + "##history-undo-" + std::to_string(i);
                            if (ImGui::MenuItem(itemLabel.c_str(), nullptr, false, !exportActive)) {
                                ctx.dispatch(state::editor::actions::Undo{i + 1});
                            }
                        }
                    }
                    if (!state.undoHistory.empty() && !state.redoHistory.empty()) {
                        ImGui::Separator();
                    }
                    if (!state.redoHistory.empty()) {
                        ImGui::MenuItem(
                            "playback.refactorEditor.menu.historyRedoSection"_tr(state.redoCount).c_str(),
                            nullptr,
                            false,
                            false
                        );
                        for (std::size_t i = 0; i < state.redoHistory.size(); ++i) {
                            std::string const itemLabel = std::to_string(i + 1) + ". "
                                                        + translateHistoryLabel(state.redoHistory[i])
                                                        + "##history-redo-" + std::to_string(i);
                            if (ImGui::MenuItem(itemLabel.c_str(), nullptr, false, !exportActive)) {
                                ctx.dispatch(state::editor::actions::Redo{i + 1});
                            }
                        }
                    }
                }
                widgets::endMenu();
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.delete"_tr().c_str(),
                    deleteShortcut.c_str(),
                    false,
                    ctx.selection.hasSelection()
                )) {
                ctx.dispatch(state::editor::actions::DeleteSelection{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.selectAll"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::SelectAll).c_str(),
                    false,
                    state.project != nullptr
                )) {
                ctx.dispatch(state::editor::actions::SelectAllKeyframes{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.copy"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::Copy).c_str(),
                    false,
                    ctx.selection.keyframeCount() > 0
                )) {
                ctx.dispatch(state::editor::actions::CopySelection{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.paste"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::Paste).c_str(),
                    false,
                    state.project != nullptr
                )) {
                ctx.dispatch(state::editor::actions::PasteAtPlayhead{});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addMarker"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::InsertMarker).c_str(),
                    false,
                    state.project != nullptr
                )) {
                ctx.dispatch(state::editor::actions::AddMarkerAtPlayhead{});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.splitClip"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::SplitClip).c_str(),
                    false,
                    ctx.ui.timelineCapabilities.canSplitClipAtPlayhead
                )) {
                ctx.dispatch(state::editor::actions::SplitClipAtPlayhead{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipInToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipInToPlayhead).c_str(),
                    false,
                    ctx.ui.timelineCapabilities.canTrimClipInAtPlayhead
                )) {
                ctx.dispatch(state::editor::actions::TrimClipAtPlayhead{true});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipOutToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipOutToPlayhead).c_str(),
                    false,
                    ctx.ui.timelineCapabilities.canTrimClipOutAtPlayhead
                )) {
                ctx.dispatch(state::editor::actions::TrimClipAtPlayhead{false});
            }
            {
                state::editing::ClipOps::ClipWithCamera hit{};
                if (state.project) {
                    static std::vector<int> const emptyTransitions;
                    auto const&                   transitions =
                        state.cameraTimeline ? state.cameraTimeline->dimensionTransitionTicks() : emptyTransitions;
                    hit = state::editing::ClipOps::resolveExportToggleClip(
                        *state.project,
                        ctx.selection,
                        state.currentTick,
                        state.totalTicks,
                        transitions
                    );
                }
                bool const canToggle = hit && !hit.camera->locked;
                if (ImGui::MenuItem(
                        "playback.refactorEditor.details.exportEnabled"_tr().c_str(),
                        input::KeyMap::displayString(input::EditorKeybind::ToggleClipExport).c_str(),
                        hit && hit.clip->exportEnabled,
                        canToggle
                    )) {
                    ctx.dispatch(state::editor::actions::ToggleSelectedClipExport{});
                }
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addScene"_tr().c_str(),
                    nullptr,
                    false,
                    state.project != nullptr
                )) {
                ctx.submitAction({EditorActionType::AddScene});
            }
            {
                bool const ranged = ctx.ui.exportUi.startTick.has_value() || ctx.ui.exportUi.endTick.has_value();
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.clearExportRange"_tr().c_str(),
                        input::KeyMap::displayString(input::EditorKeybind::ClearExportRange).c_str(),
                        false,
                        ranged
                    )) {
                    ctx.dispatch(state::editor::actions::ClearExportRange{});
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.menu.settingsEllipsis"_tr().c_str(), "Ctrl+,", false, true)) {
                ctx.dispatch(state::editor::actions::OpenSettingsModal{});
            }
            widgets::endMenu();
        }

        if (widgets::beginMenu("playback.refactorEditor.menu.view"_tr().c_str())) {
            bool const viewEnabled = state.editorVisible && !exportActive;
            if (widgets::beginMenu("playback.refactorEditor.viewport.aspectTooltip"_tr().c_str(), viewEnabled)) {
                for (auto const& preset : widgets::kAspectPresets) {
                    bool const current = std::abs(preset.ratio - ctx.ui.videoAspectRatio) < 0.01f;
                    if (ImGui::MenuItem(preset.label, nullptr, current)) {
                        ctx.dispatch(state::editor::actions::SetVideoAspectRatio{preset.ratio});
                    }
                }
                widgets::endMenu();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.viewport.autoPreview"_tr().c_str(),
                    nullptr,
                    ctx.ui.autoPreviewEnabled,
                    viewEnabled
                )) {
                ctx.dispatch(state::editor::actions::SetAutoPreviewEnabled{!ctx.ui.autoPreviewEnabled});
            }
            if (widgets::beginMenu("playback.refactorEditor.viewport.guides"_tr().c_str(), viewEnabled)) {
                ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
                core::ui::guides::GuideSet set = ctx.ui.compositionGuides;
                ImGui::MenuItem("playback.refactorEditor.viewport.guideThirds"_tr().c_str(), nullptr, &set.thirds);
                ImGui::MenuItem("playback.refactorEditor.viewport.guideCentre"_tr().c_str(), nullptr, &set.centre);
                ImGui::MenuItem("playback.refactorEditor.viewport.guideSafe"_tr().c_str(), nullptr, &set.safe);
                ImGui::PopItemFlag();
                if (!(set == ctx.ui.compositionGuides)) {
                    ctx.dispatch(state::editor::actions::SetCompositionGuides{set});
                }
                widgets::endMenu();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.cameraPath"_tr().c_str(),
                    nullptr,
                    ctx.ui.cameraPathVisible,
                    viewEnabled
                )) {
                ctx.dispatch(state::editor::actions::ToggleCameraPath{});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.viewport.infoOverlay"_tr().c_str(),
                    nullptr,
                    ctx.ui.infoOverlayVisible,
                    viewEnabled
                )) {
                ctx.dispatch(state::editor::actions::SetInfoOverlayVisible{!ctx.ui.infoOverlayVisible});
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.snap"_tr().c_str(),
                    nullptr,
                    ctx.ui.snapEnabled,
                    viewEnabled
                )) {
                ctx.dispatch(state::editor::actions::SetSnapEnabled{!ctx.ui.snapEnabled});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.maximizeViewport"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::ToggleViewportMaximized).c_str(),
                    ctx.ui.viewportMaximized,
                    viewEnabled
                )) {
                ctx.dispatch(state::editor::actions::ToggleViewportMaximized{});
            }
            widgets::endMenu();
        }

        if (widgets::beginMenu("playback.refactorEditor.menu.help"_tr().c_str())) {
            if (ImGui::MenuItem("playback.refactorEditor.menu.shortcuts"_tr().c_str())) mShortcutDialogOpen = true;
            widgets::endMenu();
        }

        drawCameraSelector(ctx);

        drawSaveIndicator(ctx);
        ImGui::PopStyleVar();
        ImGui::EndMenuBar();
    }
}

// Pinned to the bar's right end: centered project title (auto-hidden when tight) and read-only save state indicator.
void EditorMenuBar::drawSaveIndicator(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;

    float const       scale     = metrics::scale();
    float const       groupGap  = 12.0f * scale;
    std::string const saveLabel = state.persistence.dirty ? "playback.refactorEditor.menu.unsaved"_tr()
                                                          : "playback.refactorEditor.menu.saved"_tr();
    float const       barHeight = ImGui::GetWindowHeight();
    float const       barLeft   = ImGui::GetWindowPos().x;
    float const       barWidth  = ImGui::GetWindowWidth();
    float const       dotD      = std::round(6.0f * scale);
    float const       saveW     = dotD + metrics::iconTextGap() + ImGui::CalcTextSize(saveLabel.c_str()).x;
    float const       rightPad  = std::max(ImGui::GetStyle().WindowPadding.x, std::round(12.0f * scale));
    float const       barRight  = barLeft + barWidth - rightPad;
    float const       saveX     = barRight - saveW;
    ImVec2 const      cursor    = ImGui::GetCursorScreenPos();
    // Nothing is drawn over the menus when the bar is too narrow.
    if (saveX < cursor.x + groupGap) return;

    float const barTop    = ImGui::GetWindowPos().y;
    float const saveTextY = std::round(barTop + (barHeight - ImGui::GetTextLineHeight()) * 0.5f);

    std::string const projectName = projectDisplayName(state.persistence.projectFile);
    if (!projectName.empty()) {
        float const titleW     = ImGui::CalcTextSize(projectName.c_str()).x;
        float const leftBound  = cursor.x + groupGap;
        float const rightBound = saveX - groupGap;
        float const centerX    = std::round(barLeft + (barWidth - titleW) * 0.5f);
        float const titleX     = std::max(leftBound, centerX);
        if (titleX + titleW <= rightBound) {
            ImGui::GetWindowDrawList()->AddText({titleX, saveTextY}, theme::kTextSecondary, projectName.c_str());
        }
    }

    // Saved means the project file holds every edit; autosave writes pending edits within its interval.
    ImGui::GetWindowDrawList()->AddCircleFilled(
        {saveX + dotD * 0.5f, std::round(barTop + barHeight * 0.5f)},
        dotD * 0.5f,
        state.persistence.dirty ? theme::kWarning : theme::withAlpha(theme::kSuccess, 0xa0)
    );
    // Drawn directly: a text item in the menu bar is pushed down by the bar's frame padding.
    float const saveTextX = saveX + dotD + metrics::iconTextGap();
    ImGui::GetWindowDrawList()->AddText({saveTextX, saveTextY}, theme::kTextDim, saveLabel.c_str());
    if (ImGui::IsWindowHovered()
        && ImGui::IsMouseHoveringRect(
            {saveX, saveTextY},
            {saveTextX + ImGui::CalcTextSize(saveLabel.c_str()).x, saveTextY + ImGui::GetTextLineHeight()}
        )) {
        auto const&       file = state.persistence.projectFile;
        std::string const name =
            file.substr(file.find_last_of("/\\") == std::string::npos ? 0 : file.find_last_of("/\\") + 1);
        std::string text = file.empty() ? "playback.refactorEditor.menu.noProjectFile"_tr()
                                        : "playback.refactorEditor.menu.projectFile"_tr(name);
        if (state.persistence.dirty && state.persistence.autosaveInSeconds >= 0) {
            text += "\n"
                  + "playback.refactorEditor.menu.autosaveIn"_tr(std::to_string(state.persistence.autosaveInSeconds));
        } else if (!state.persistence.dirty && state.persistence.savedAt != std::chrono::system_clock::time_point{}) {
            std::time_t const savedTime = std::chrono::system_clock::to_time_t(state.persistence.savedAt);
            std::tm const     local     = playback::utils::localTime(savedTime);
            char              clock[16]{};
            std::strftime(clock, sizeof(clock), "%H:%M:%S", &local);
            text += "\n" + "playback.refactorEditor.menu.lastSaved"_tr(std::string(clock));
        }
        ImGui::SetTooltip("%s", text.c_str());
    }
}

void EditorMenuBar::drawShortcutDialog() {
    char const* const popupId = "##KeyboardShortcuts";
    if (mShortcutDialogOpen) ImGui::OpenPopup(popupId);
    if (!ImGui::IsPopupOpen(popupId)) return;

    // Measured at the popup's own font size, so the sheet is sized and laid out before it opens.
    ImGuiStyle const& style     = ImGui::GetStyle();
    float const       font      = popupFontSize();
    float const       scale     = std::max(1.0f, font / 14.0f);
    ImFont* const     fontFace  = ImGui::GetFont();
    auto const        textWidth = [&](std::string const& text) {
        return std::ceil(fontFace->CalcTextSizeA(font, FLT_MAX, 0.0f, text.c_str()).x);
    };
    ImVec2 const padding{20.0f * scale, 14.0f * scale};
    ImVec2 const cellPadding{8.0f * scale, 2.0f * scale};
    float const  rowHeight    = font + cellPadding.y * 2.0f;
    float const  buttonHeight = font + style.FramePadding.y * 2.0f + 6.0f * scale;
    float const  columnGap    = 32.0f * scale;
    float const  headerTop    = 8.0f;

    std::vector<ShortcutGroup> const groups      = shortcutGroups();
    auto const                       buildColumn = [&](std::initializer_list<size_t> indices) {
        ShortcutColumn column;
        float          descriptionWidth = 0.0f;
        for (size_t const index : indices) {
            auto const& group = groups[index];
            column.groups.push_back(index);
            // Mirrors sectionHeader plus one table row per shortcut.
            column.height += (headerTop + 1.0f) * scale + font + style.ItemSpacing.y * 4.0f
                           + rowHeight * static_cast<float>(group.rows.size());
            column.width = std::max(column.width, textWidth(group.title));
            for (auto const& [keys, description] : group.rows) {
                column.keyWidth  = std::max(column.keyWidth, textWidth(keys));
                descriptionWidth = std::max(descriptionWidth, textWidth(description));
            }
        }
        // The slack keeps the longest description from wrapping over a rounding difference.
        column.width = std::max(column.width, column.keyWidth + cellPadding.x * 2.0f + descriptionWidth + 2.0f * scale);
        return column;
    };
    // Playback and application shortcuts together are about as tall as the editing list.
    ShortcutColumn const stacked = buildColumn({0, 1, 2});
    ShortcutColumn const left    = buildColumn({0, 2});
    ShortcutColumn const right   = buildColumn({1});

    auto const* const viewport  = ImGui::GetMainViewport();
    float const       margin    = 12.0f * scale;
    float const       maxWidth  = std::max(1.0f, viewport->WorkSize.x - margin * 2.0f);
    float const       maxHeight = std::max(1.0f, viewport->WorkSize.y - margin * 2.0f);
    // Title bar, title line, both separators and the close button around the scrolling list.
    float const chromeHeight =
        font + style.FramePadding.y * 2.0f + padding.y * 2.0f + font + buttonHeight + style.ItemSpacing.y * 4.0f + 2.0f;
    // The list keeps a scrollbar's width spare, so one appearing never squeezes the text.
    float const frameWidth     = padding.x * 2.0f + style.ScrollbarSize;
    float const twoColumnWidth = frameWidth + left.width + columnGap + right.width;
    // Two columns once one would not fit the viewport's height, as long as the viewport is wide enough for them.
    bool const  twoColumns  = chromeHeight + stacked.height > maxHeight && twoColumnWidth <= maxWidth;
    float const dialogWidth = std::min(maxWidth, twoColumns ? twoColumnWidth : frameWidth + stacked.width);

    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize({dialogWidth, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({dialogWidth, 0.0f}, {dialogWidth, maxHeight});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale);
    bool const visible = ImGui::BeginPopupModal(
        popupId,
        &mShortcutDialogOpen,
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
            | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar(2);
    if (!visible) return;

    ImGui::TextUnformatted("playback.refactorEditor.shortcuts.title"_tr().c_str());
    ImGui::Separator();

    // Only the list scrolls on a short viewport; the close button below it always stays on screen.
    float const footerHeight  = style.ItemSpacing.y * 2.0f + 1.0f + buttonHeight + padding.y;
    float const maxBodyHeight = std::max(rowHeight * 4.0f, maxHeight - ImGui::GetCursorPosY() - footerHeight);
    ImGui::SetNextWindowSizeConstraints({0.0f, 0.0f}, {FLT_MAX, maxBodyHeight});
    ImGui::BeginChild("##shortcut-body", {0.0f, 0.0f}, ImGuiChildFlags_AutoResizeY);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, cellPadding);
    auto const drawColumn = [&](ShortcutColumn const& column) {
        for (size_t const index : column.groups) {
            auto const& group = groups[index];
            ImGui::PushID(static_cast<int>(index));
            sectionHeader(group.title.c_str(), headerTop);
            if (ImGui::BeginTable("##shortcuts", 2, ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("##key", ImGuiTableColumnFlags_WidthFixed, column.keyWidth);
                ImGui::TableSetupColumn("##command", ImGuiTableColumnFlags_WidthStretch);
                for (auto const& [keys, description] : group.rows) shortcutRow(keys, description);
                ImGui::EndTable();
            }
            ImGui::PopID();
        }
    };
    if (twoColumns) {
        // Spacing between the two columns is twice the horizontal cell padding.
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {columnGap * 0.5f, 0.0f});
        bool const columns = ImGui::BeginTable("##shortcut-columns", 2, ImGuiTableFlags_SizingStretchProp);
        if (columns) {
            ImGui::TableSetupColumn("##left", ImGuiTableColumnFlags_WidthFixed, left.width);
            ImGui::TableSetupColumn("##right", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableNextRow();
        }
        ImGui::PopStyleVar();
        if (columns) {
            ImGui::TableSetColumnIndex(0);
            drawColumn(left);
            ImGui::TableSetColumnIndex(1);
            drawColumn(right);
            ImGui::EndTable();
        }
    } else {
        drawColumn(stacked);
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();

    ImGui::Separator();
    std::string const closeLabel = "playback.refactorEditor.shortcuts.close"_tr();
    float const       closeWidth =
        std::max(96.0f * scale, ImGui::CalcTextSize(closeLabel.c_str()).x + style.FramePadding.x * 4.0f);
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - closeWidth - padding.x));
    if (ImGui::Button(closeLabel.c_str(), {closeWidth, buttonHeight})) {
        mShortcutDialogOpen = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace playback::editor::ui
