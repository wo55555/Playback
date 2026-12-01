#include "EditorMenuBar.h"

#include "playback/Playback.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/StatusBarText.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"
#include "ll/api/i18n/I18n.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;

using namespace ll::i18n_literals;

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
             {key(EditorKeybind::BoxSelectTool), "playback.refactorEditor.shortcuts.boxSelectTool"_tr()},
             {key(EditorKeybind::SplitClip), "playback.refactorEditor.shortcuts.splitClip"_tr()},
             {shortcutPair(EditorKeybind::TrimClipInToPlayhead, EditorKeybind::TrimClipOutToPlayhead),
              "playback.refactorEditor.shortcuts.trimClipEdges"_tr()},
             {key(EditorKeybind::ToggleClipExport), "playback.refactorEditor.shortcuts.toggleClipExport"_tr()},
             {"1 / 2 / 3", "playback.refactorEditor.shortcuts.selectCamera"_tr()},
             {key(EditorKeybind::DeleteSelection), "playback.refactorEditor.shortcuts.delete"_tr()},
             {key(EditorKeybind::SelectAll), "playback.refactorEditor.shortcuts.selectAll"_tr()},
             {"Ctrl+Click / Alt+Drag", "playback.refactorEditor.shortcuts.boxSelect"_tr()},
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

} // namespace

void EditorMenuBar::draw(PanelContext const& ctx) {
    drawMenus(ctx);
    drawShortcutDialog();
}

void EditorMenuBar::drawMenus(PanelContext const& ctx) {
    auto const& state          = ctx.state;
    auto const& capabilities   = state.capabilities;
    auto const  exportActive   = exporting::isExportActive(state.exportStatus.state);
    auto const  exportShortcut = input::KeyMap::displayString(input::EditorKeybind::OpenExport);
    auto const  undoShortcut   = input::KeyMap::displayString(input::EditorKeybind::Undo);
    auto const  redoShortcut   = input::KeyMap::displayString(input::EditorKeybind::Redo);
    auto const  deleteShortcut = input::KeyMap::displayString(input::EditorKeybind::DeleteSelection);
    auto const  saveShortcut   = input::KeyMap::displayString(input::EditorKeybind::SaveProject);
    if (ImGui::BeginMenuBar()) {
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
                    "playback.refactorEditor.menu.export"_tr().c_str(),
                    exportShortcut.c_str(),
                    false,
                    capabilities.videoExport && !exportActive && state.totalTicks > 0
                )) {
                ctx.commands.openExportDialog();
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
                ctx.commands.undo();
            }
            std::string const redoText =
                (state.canRedo && !state.redoLabel.empty())
                    ? ("playback.refactorEditor.menu.redoAction"_tr(translateHistoryLabel(state.redoLabel))
                       + "###menu-redo")
                    : ("playback.refactorEditor.menu.redo"_tr() + "###menu-redo");
            if (ImGui::MenuItem(redoText.c_str(), redoShortcut.c_str(), false, state.canRedo && !exportActive)) {
                ctx.commands.redo();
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
                                ctx.commands.undo(i + 1);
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
                                ctx.commands.redo(i + 1);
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
                (void)ctx.commands.deleteSelection();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.selectAll"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::SelectAll).c_str(),
                    false,
                    state.project != nullptr
                )) {
                (void)ctx.commands.selectAllKeyframes();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.copy"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::Copy).c_str(),
                    false,
                    ctx.selection.keyframeCount() > 0
                )) {
                (void)ctx.commands.copySelection();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.paste"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::Paste).c_str(),
                    false,
                    state.project != nullptr
                )) {
                (void)ctx.commands.pasteAtPlayhead();
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addMarker"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::InsertMarker).c_str(),
                    false,
                    state.project != nullptr
                )) {
                (void)ctx.commands.addMarkerAtPlayhead();
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.splitClip"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::SplitClip).c_str(),
                    false,
                    ctx.commands.canSplitClipAtPlayhead()
                )) {
                (void)ctx.commands.splitClipAtPlayhead();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipInToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipInToPlayhead).c_str(),
                    false,
                    ctx.commands.canTrimClipAtPlayhead(true)
                )) {
                (void)ctx.commands.trimClipAtPlayhead(true);
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipOutToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipOutToPlayhead).c_str(),
                    false,
                    ctx.commands.canTrimClipAtPlayhead(false)
                )) {
                (void)ctx.commands.trimClipAtPlayhead(false);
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
                    (void)ctx.commands.toggleSelectedClipExport();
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
                bool const ranged =
                    ctx.commands.exportStartTick() > 0
                    || (ctx.commands.exportEndTick() >= 0 && ctx.commands.exportEndTick() < state.totalTicks);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.clearExportRange"_tr().c_str(),
                        input::KeyMap::displayString(input::EditorKeybind::ClearExportRange).c_str(),
                        false,
                        ranged
                    )) {
                    ctx.commands.clearExportRange();
                }
            }
            widgets::endMenu();
        }

        if (widgets::beginMenu("playback.refactorEditor.menu.view"_tr().c_str())) {
            bool const viewEnabled = state.editorVisible && !exportActive;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.cameraPath"_tr().c_str(),
                    nullptr,
                    ctx.commands.isCameraPathVisible(),
                    viewEnabled
                )) {
                ctx.commands.toggleCameraPath();
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.viewport.infoOverlay"_tr().c_str(),
                    nullptr,
                    ctx.commands.isInfoOverlayVisible(),
                    viewEnabled
                )) {
                ctx.commands.setInfoOverlayVisible(!ctx.commands.isInfoOverlayVisible());
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.viewport.autoPreview"_tr().c_str(),
                    nullptr,
                    ctx.commands.isAutoPreviewEnabled(),
                    viewEnabled
                )) {
                ctx.commands.setAutoPreviewEnabled(!ctx.commands.isAutoPreviewEnabled());
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.snap"_tr().c_str(),
                    nullptr,
                    ctx.commands.isSnapEnabled(),
                    viewEnabled
                )) {
                ctx.commands.setSnapEnabled(!ctx.commands.isSnapEnabled());
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.menu.maximizeViewport"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::ToggleViewportMaximized).c_str(),
                    ctx.commands.isViewportMaximized(),
                    viewEnabled
                )) {
                ctx.commands.toggleViewportMaximized();
            }
            widgets::endMenu();
        }

        if (widgets::beginMenu("playback.refactorEditor.menu.help"_tr().c_str())) {
            if (ImGui::MenuItem("playback.refactorEditor.menu.shortcuts"_tr().c_str())) mShortcutDialogOpen = true;
            widgets::endMenu();
        }

        drawExportGroup(ctx);
        ImGui::EndMenuBar();
    }
}

// Pinned to the bar's right end: the save state, then the primary button that opens the 导出 page. The button is
// disabled only while the page can't open (no export support, an empty replay, an export already running); a
// setting that blocks the export itself is fixed on the page.
void EditorMenuBar::drawExportGroup(PanelContext const& ctx) {
    auto const& state        = ctx.state;
    bool const  exportActive = exporting::isExportActive(state.exportStatus.state);
    bool const  canOpen      = state.capabilities.videoExport && state.totalTicks > 0 && !exportActive;

    float const       scale     = metrics::scale();
    float const       padX      = 12.0f * scale;
    float const       groupGap  = 12.0f * scale;
    std::string const icon      = ICON_EXPORT;
    std::string const label     = "playback.refactorEditor.menu.export"_tr();
    std::string const saveLabel = state.persistence.dirty ? "playback.refactorEditor.menu.unsaved"_tr()
                                                          : "playback.refactorEditor.menu.saved"_tr();
    float const       iconW     = ImGui::CalcTextSize(icon.c_str()).x;
    float const       labelW    = ImGui::CalcTextSize(label.c_str()).x;
    float const       buttonW   = padX * 2.0f + iconW + metrics::iconTextGap() + labelW;
    // The bar is the whole window; the button keeps half the frame padding clear above and below.
    float const barHeight = ImGui::GetWindowHeight();
    float const buttonH =
        std::min(metrics::control(), barHeight - 2.0f * std::round(ImGui::GetStyle().FramePadding.y * 0.5f));
    float const       dotD      = std::round(6.0f * scale);
    float const       saveW     = dotD + metrics::iconTextGap() + ImGui::CalcTextSize(saveLabel.c_str()).x;
    float const       barRight  = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    float const       buttonX   = barRight - buttonW;
    float const       saveX     = buttonX - groupGap - saveW;
    ImVec2 const      cursor    = ImGui::GetCursorScreenPos();
    // Nothing is drawn over the menus when the bar is too narrow.
    if (saveX < cursor.x + groupGap) return;

    float const barTop = ImGui::GetWindowPos().y;
    // Saved means the project file holds every edit; autosave writes pending edits within its interval.
    ImGui::GetWindowDrawList()->AddCircleFilled(
        {saveX + dotD * 0.5f, std::round(barTop + barHeight * 0.5f)},
        dotD * 0.5f,
        state.persistence.dirty ? theme::kWarning : theme::withAlpha(theme::kSuccess, 0xa0)
    );
    // Drawn directly: a text item in the menu bar is pushed down by the bar's frame padding.
    float const saveTextX = saveX + dotD + metrics::iconTextGap();
    float const saveTextY = std::round(barTop + (barHeight - ImGui::GetTextLineHeight()) * 0.5f);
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
            std::tm           local{};
            localtime_s(&local, &savedTime);
            char clock[16]{};
            std::strftime(clock, sizeof(clock), "%H:%M:%S", &local);
            text += "\n" + "playback.refactorEditor.menu.lastSaved"_tr(std::string(clock));
        }
        ImGui::SetTooltip("%s", text.c_str());
    }

    ImGui::SetCursorScreenPos({buttonX, barTop + (barHeight - buttonH) * 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonPrimary);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kAccentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kAccent);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kIconHighlight);
    ImGui::BeginDisabled(!canOpen);
    ImVec2 const buttonMin = ImGui::GetCursorScreenPos();
    if (ImGui::Button("##menu-export-button", {buttonW, buttonH})) ctx.commands.openExportDialog();
    auto* const drawList = ImGui::GetWindowDrawList();
    ImU32 const textCol  = ImGui::GetColorU32(ImGuiCol_Text);
    float const textY    = buttonMin.y + (buttonH - ImGui::GetTextLineHeight()) * 0.5f;
    drawList->AddText({buttonMin.x + padX, textY}, textCol, icon.c_str());
    drawList->AddText({buttonMin.x + padX + iconW + metrics::iconTextGap(), textY}, textCol, label.c_str());
    ImGui::EndDisabled();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);

    std::string tooltip;
    if (!canOpen) {
        tooltip = exportActive ? "playback.refactorEditor.menu.exportBusy"_tr()
                               : "playback.refactorEditor.status.exportUnavailable"_tr();
    } else {
        tooltip = "playback.refactorEditor.menu.exportTooltip"_tr(
            input::KeyMap::displayString(input::EditorKeybind::OpenExport)
        );
        auto const& readiness = ctx.commands.exportReadiness();
        if (!readiness.ready && readiness.issueLangKey) {
            tooltip +=
                "\n"
                + std::string(ll::i18n::getInstance().get(ui::status_bar::fullLangKey(readiness.issueLangKey), {}));
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", tooltip.c_str());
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
