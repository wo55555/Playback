#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/replay/ReplaySession.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/TimelineNavigation.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <ranges>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace timeline_detail;

namespace {
constexpr float kMarkerHalfWidth = 5.0f;

using widgets::formatTick;
using widgets::formatTickCompact;
using widgets::iconButton;

int majorTickStep(float pixelsPerTick, float minimumSpacing) {
    constexpr int steps[] = {
        kTicksPerSecond,
        kTicksPerSecond * 2,
        kTicksPerSecond * 5,
        kTicksPerSecond * 10,
        kTicksPerSecond * 20,
        kTicksPerSecond * 30,
        kTicksPerSecond * 60,
        kTicksPerSecond * 120,
        kTicksPerSecond * 300,
        kTicksPerSecond * 600,
    };
    for (int step : steps)
        if (static_cast<float>(step) * pixelsPerTick >= minimumSpacing) return step;
    return steps[std::size(steps) - 1];
}

int computeMajorTickStep(float pixelsPerTick, float labelFontSize, int totalTicks) {
    ImFont* const     font         = ImGui::GetFont();
    std::string const longest      = formatTickCompact(totalTicks);
    float const       minimumMajor = std::max(
        metrics::font() * 6.0f,
        font->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, longest.c_str()).x + 30.0f * metrics::scale()
    );
    return majorTickStep(pixelsPerTick, minimumMajor);
}

float maxScrollFor(float canvasWidth, float zoom, int totalTicks) {
    float const fit = canvasWidth / static_cast<float>(std::max(1, totalTicks));
    return std::max(0.0f, static_cast<float>(totalTicks) * fit * zoom - canvasWidth);
}

bool speedTrackEquals(state::editing::model::SpeedTrack const& a, state::editing::model::SpeedTrack const& b) {
    if (a.enabled != b.enabled || a.keysByTick.size() != b.keysByTick.size()) return false;
    auto itA = a.keysByTick.begin();
    auto itB = b.keysByTick.begin();
    for (; itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first) return false;
        auto const& ka = itA->second;
        auto const& kb = itB->second;
        if (ka.speed != kb.speed || ka.interpolationType != kb.interpolationType || ka.bezierCtrl1.x != kb.bezierCtrl1.x
            || ka.bezierCtrl1.y != kb.bezierCtrl1.y || ka.bezierCtrl2.x != kb.bezierCtrl2.x
            || ka.bezierCtrl2.y != kb.bezierCtrl2.y) {
            return false;
        }
    }
    return true;
}

} // namespace

std::string TimelinePanel::markerAt(
    PanelContext const&  ctx,
    Layout const&        layout,
    TimelineScale const& scale,
    ImVec2               mouse
) const {
    auto const project = ctx.state.project;
    if (!project || mouse.y < layout.rulerTop || mouse.y > layout.bodyTop || mouse.x < layout.canvasLeft
        || mouse.x > layout.fullMax.x) {
        return {};
    }
    float const reach    = kMarkerHalfWidth * metrics::scale() + 2.0f;
    float       bestDist = reach;
    std::string best;
    for (auto const& marker : project->markers) {
        float const distance = std::abs(scale.xAt(static_cast<float>(marker.tick)) - mouse.x);
        if (distance <= bestDist) {
            bestDist = distance;
            best     = marker.id;
        }
    }
    return best;
}

void TimelinePanel::drawMarkers(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale) {
    auto const project = ctx.state.project;
    if (!project || project->markers.empty()) return;
    auto*       drawList = ImGui::GetWindowDrawList();
    auto const* selected = ctx.selection.getAs<state::editing::model::SelectedMarker>();
    float const half     = kMarkerHalfWidth * metrics::scale();
    float const bottom   = layout.bodyTop - 1.0f;
    float const top      = layout.rulerTop + (layout.bodyTop - layout.rulerTop) * 0.35f;
    ImVec2 const mouse   = ImGui::GetMousePos();
    for (auto const& marker : project->markers) {
        bool const  dragging = mMarkerDragId == marker.id && mMarkerDragMoved;
        int const   tick     = dragging ? mMarkerDragTick : marker.tick;
        float const x        = scale.xAt(static_cast<float>(tick));
        if (x < layout.canvasLeft - half || x > layout.fullMax.x + half) continue;
        bool const  active = dragging || (selected && selected->markerId == marker.id);
        ImU32 const color  = active ? theme::kIconHighlight : theme::kWarning;
        // A tag shape pointing down at its tick, plus a faint line through the lanes.
        drawList->AddLine({x, layout.bodyTop}, {x, layout.bodyBottom}, theme::withAlpha(color, active ? 150 : 70), 1.0f);
        float const shoulder = bottom - half;
        drawList->AddRectFilled({x - half, top}, {x + half, shoulder}, color, 1.5f);
        drawList->AddTriangleFilled({x - half, shoulder}, {x + half, shoulder}, {x, bottom}, color);
        if (std::abs(mouse.x - x) <= half + 2.0f && mouse.y >= layout.rulerTop && mouse.y <= layout.bodyTop
            && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && mMarkerDragId.empty()) {
            ImGui::SetTooltip("%s  %s", marker.label.c_str(), formatTick(marker.tick).c_str());
        }
    }
}

float TimelinePanel::drawTimecodeReadout(PanelContext const& ctx, float height, int displayTick) {
    float const       scale    = metrics::scale();
    float const       x        = metrics::gutter() + 2.0f * scale;
    std::string const curStr   = formatTick(displayTick);
    std::string const totalStr = "  /  " + formatTick(ctx.state.totalTicks);
    float const       curW     = ImGui::CalcTextSize(curStr.c_str()).x;
    float const       totalW   = ImGui::CalcTextSize(totalStr.c_str()).x;
    ImVec2 const      childPos = ImGui::GetWindowPos();
    float const       textY    = widgets::textYForCentre(childPos.y + height * 0.5f, curStr.c_str());
    auto*             drawList = ImGui::GetWindowDrawList();
    drawList->AddText({childPos.x + x, textY}, IM_COL32(0xf6, 0xb8, 0x4c, 0xff), curStr.c_str());
    drawList->AddText({childPos.x + x + curW, textY}, theme::kTextDim, totalStr.c_str());
    return x + curW + totalW;
}

float TimelinePanel::drawTransportGroup(
    PanelContext const& ctx,
    float               height,
    float               width,
    float               minStartX,
    float               maxRightX,
    float               fallbackRightX
) {
    auto const& state   = ctx.state;
    float const scale   = metrics::scale();
    float const unit    = metrics::iconButton();
    float const rowY    = std::max(0.0f, (height - unit) * 0.5f);
    float const divGap  = metrics::gutter();
    float const chipGap = metrics::gutter();
    char        speedLabel[24]{};
    std::snprintf(speedLabel, sizeof(speedLabel), "%.2fx", state.playbackSpeed);

    int const   total          = std::max(0, state.totalTicks);
    int const   currentTick    = std::clamp(mPendingSeekTick >= 0 ? mPendingSeekTick : state.currentTick, 0, total);
    bool const  canStepBack    = total > 0 && currentTick > 0;
    bool const  canStepForward = total > 0 && currentTick < total;
    int const   exportIn       = ctx.commands.exportStartTick();
    int const   exportOut      = ctx.commands.exportEndTick();
    bool const  hasIn          = total > 0 && exportIn > 0 && (exportOut < 0 || exportIn < exportOut);
    bool const  hasOut     = total > 0 && exportOut >= 0 && exportOut < total && (exportIn < 0 || exportOut > exportIn);
    bool const  ranged     = hasIn || hasOut;
    float const speedWidth = widgets::dropdownChipWidth(speedLabel);
    float const ioBtnW         = std::round(unit * 0.78f);
    float const ioGap          = std::max(2.0f, std::round(2.0f * scale));
    float const ioGroupW   = ioBtnW * 2.0f + ioGap;
    float const groupWidth =
        unit * 5.0f + 4.0f + divGap * 2.0f + 1.0f + speedWidth + chipGap + unit + divGap * 2.0f + 1.0f + ioGroupW;
    float const idealStartX       = (width - groupWidth) * 0.5f;
    float const maxStartX         = maxRightX - groupWidth;
    float const fallbackMaxStartX = fallbackRightX - groupWidth;
    float const startX            = maxStartX >= minStartX ? std::clamp(idealStartX, minStartX, maxStartX)
                                  : fallbackMaxStartX >= minStartX ? std::clamp(idealStartX, minStartX, fallbackMaxStartX)
                                                                   : minStartX;

    ImGui::SetCursorPos({startX, rowY});
    using widgets::VectorIcon;
    if (widgets::vectorIconButton(
            "transport-start",
            VectorIcon::SkipStart,
            "playback.refactorEditor.timeline.skipToStart"_tr().c_str(),
            false,
            canStepBack
        ))
        seekSmartEdge(ctx, false);
    ImGui::SameLine(0.0f, 1.0f);
    if (widgets::vectorIconButton(
            "transport-prev",
            VectorIcon::StepBack,
            "playback.refactorEditor.timeline.previousTick"_tr().c_str(),
            false,
            canStepBack
        ))
        seekRelative(ctx, -1);
    ImGui::SameLine(0.0f, 1.0f);
    if (widgets::vectorIconButton(
            "transport-play",
            state.paused ? VectorIcon::Play : VectorIcon::Pause,
            (state.paused ? "playback.refactorEditor.timeline.play"_tr()
                          : "playback.refactorEditor.timeline.pause"_tr())
                .c_str(),
            false,
            total > 0
        )) {
        ctx.submitAction({EditorActionType::TogglePause});
    }
    ImGui::SameLine(0.0f, 1.0f);
    if (widgets::vectorIconButton(
            "transport-next",
            VectorIcon::StepForward,
            "playback.refactorEditor.timeline.nextTick"_tr().c_str(),
            false,
            canStepForward
        ))
        seekRelative(ctx, 1);
    ImGui::SameLine(0.0f, 1.0f);
    if (widgets::vectorIconButton(
            "transport-end",
            VectorIcon::SkipEnd,
            "playback.refactorEditor.timeline.skipToEnd"_tr().c_str(),
            false,
            canStepForward
        ))
        seekSmartEdge(ctx, true);

    ImVec2 const childPos = ImGui::GetWindowPos();
    float const  divX     = childPos.x + startX + unit * 5.0f + 4.0f + divGap;
    float const  divPad   = 6.0f * scale;
    ImGui::GetWindowDrawList()
        ->AddLine({divX, childPos.y + divPad}, {divX, childPos.y + height - divPad}, theme::kLine, 1.0f);

    ImGui::SameLine(0.0f, divGap * 2.0f + 1.0f);
    if (widgets::dropdownChip(
            "transport-speed",
            speedLabel,
            "playback.refactorEditor.timeline.speedTooltip"_tr().c_str()
        )) {
        widgets::openAnchoredPopup("##transport-speed-menu");
    }
    // The menu lists the speeds themselves; stepping up and down stays on the keyboard shortcuts.
    if (widgets::beginAnchoredPopup("##transport-speed-menu")) {
        for (float const speed : replay::ReplaySession::playbackSpeeds()) {
            char label[16]{};
            std::snprintf(label, sizeof(label), "%gx", static_cast<double>(speed));
            if (ImGui::MenuItem(label, nullptr, std::abs(state.playbackSpeed - speed) < 0.0001f)) {
                EditorAction action{EditorActionType::SetPlaybackSpeed};
                action.speed = speed;
                ctx.submitAction(std::move(action));
            }
        }
        widgets::endAnchoredPopup();
    }

    bool const maximized = ctx.commands.isViewportMaximized();
    ImGui::SameLine(0.0f, chipGap);
    if (widgets::vectorIconButton(
            "transport-maximize",
            maximized ? VectorIcon::Restore : VectorIcon::Maximize,
            (maximized ? "playback.refactorEditor.timeline.restore"_tr()
                       : "playback.refactorEditor.timeline.maximize"_tr())
                .c_str(),
            maximized
        )) {
        ctx.commands.toggleViewportMaximized();
    }

    float const div2X =
        childPos.x + startX + unit * 5.0f + 4.0f + divGap * 2.0f + 1.0f + speedWidth + chipGap + unit + divGap;
    ImGui::GetWindowDrawList()
        ->AddLine({div2X, childPos.y + divPad}, {div2X, childPos.y + height - divPad}, theme::kLine, 1.0f);

    std::string inTooltip = "playback.refactorEditor.timeline.setInPoint"_tr() + " ("
                          + input::KeyMap::displayString(input::EditorKeybind::MarkExportIn) + ")";
    if (hasIn) {
        inTooltip += "\n" + "playback.refactorEditor.timeline.currentInPoint"_tr(widgets::formatTick(exportIn));
    }
    inTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();

    std::string outTooltip = "playback.refactorEditor.timeline.setOutPoint"_tr() + " ("
                           + input::KeyMap::displayString(input::EditorKeybind::MarkExportOut) + ")";
    if (hasOut) {
        outTooltip += "\n" + "playback.refactorEditor.timeline.currentOutPoint"_tr(widgets::formatTick(exportOut));
    }
    outTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();

    ImGui::SameLine(0.0f, divGap * 2.0f + 1.0f);
    {
        auto*        ioDrawList = ImGui::GetWindowDrawList();
        ImVec2 const ioOrigin   = ImGui::GetCursorScreenPos();
        float const  rounding   = theme::kButtonRounding * scale;

        auto const drawIoButton = [&](char const* id, ImVec2 const btnOrigin, VectorIcon icon, char const* tooltip) {
            ImVec2 const btnMax{btnOrigin.x + ioBtnW, btnOrigin.y + unit};
            ImGui::SetCursorScreenPos(btnOrigin);
            ImGui::BeginDisabled(total <= 0);
            bool const clicked = ImGui::InvisibleButton(id, {ioBtnW, unit});
            bool const hovered = total > 0 && ImGui::IsItemHovered();
            bool const held    = total > 0 && ImGui::IsItemActive();
            ImGui::EndDisabled();

            if (held || hovered) {
                ImU32 const fill = held ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xb0);
                ioDrawList->AddRectFilled(btnOrigin, btnMax, fill, rounding, ImDrawFlags_RoundCornersAll);
                ioDrawList
                    ->AddRect(btnOrigin, btnMax, theme::kButtonBorder, rounding, ImDrawFlags_RoundCornersAll, 1.0f);
            }

            ImU32 const iconColor =
                total <= 0 ? theme::kTextDim : (hovered ? theme::kIconHighlight : theme::kIconInactive);
            widgets::drawVectorIcon(
                ioDrawList,
                {btnOrigin.x + ioBtnW * 0.5f, btnOrigin.y + unit * 0.5f},
                unit * 0.84f,
                iconColor,
                icon
            );
            widgets::itemTooltip(tooltip);
            return clicked;
        };

        if (drawIoButton("transport-mark-in", ioOrigin, VectorIcon::MarkIn, inTooltip.c_str())) {
            if (ImGui::GetIO().KeyShift) {
                seekTo(
                    ctx,
                    state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, false)
                );
            } else {
                ctx.commands.markExportPoint(true);
            }
        }
        if (total > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right))
            widgets::openAnchoredPopup("##transport-io-menu");

        if (drawIoButton(
                "transport-mark-out",
                {ioOrigin.x + ioBtnW + ioGap, ioOrigin.y},
                VectorIcon::MarkOut,
                outTooltip.c_str()
            )) {
            if (ImGui::GetIO().KeyShift) {
                seekTo(
                    ctx,
                    state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, true)
                );
            } else {
                ctx.commands.markExportPoint(false);
            }
        }
        if (total > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right))
            widgets::openAnchoredPopup("##transport-io-menu");
    }

    if (widgets::beginAnchoredPopup("##transport-io-menu")) {
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.setInPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::MarkExportIn).c_str(),
                false,
                total > 0
            )) {
            ctx.commands.markExportPoint(true);
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.setOutPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::MarkExportOut).c_str(),
                false,
                total > 0
            )) {
            ctx.commands.markExportPoint(false);
        }
        ImGui::Separator();
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.jumpToInPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::JumpExportIn).c_str(),
                false,
                total > 0
            )) {
            seekTo(ctx, state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, false));
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.jumpToOutPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::JumpExportOut).c_str(),
                false,
                total > 0
            )) {
            seekTo(ctx, state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, true));
        }
        ImGui::Separator();
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.clearExportRange"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::ClearExportRange).c_str(),
                false,
                ranged
            )) {
            ctx.commands.clearExportRange();
        }
        widgets::endAnchoredPopup();
    }

    return startX;
}

void TimelinePanel::drawTitleRow(PanelContext const& ctx, Layout const& layout, int displayTick) {
    float const scale    = metrics::scale();
    float const height   = layout.titleBottom - layout.fullMin.y;
    float const width    = layout.fullMax.x - layout.fullMin.x;
    auto*       drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(layout.fullMin, {layout.fullMax.x, layout.titleBottom}, theme::kBgHeader);
    drawList->AddLine({layout.fullMin.x, layout.titleBottom}, {layout.fullMax.x, layout.titleBottom}, theme::kBorder);

    ImGui::SetCursorScreenPos(layout.fullMin);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild("##TimelineTitle", {width, height}, false, ImGuiWindowFlags_NoScrollbar);
    bool const  exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);
    float const timeRight     = drawTimecodeReadout(ctx, height, displayTick);
    float const unit          = metrics::iconButton();
    float const rowY          = std::max(0.0f, (height - unit) * 0.5f);
    float const divGap        = metrics::gutter();
    float const clusterGap    = 2.0f;
    float const rightClusterW = unit * 2.0f + clusterGap;
    float const rightClusterX = std::max(0.0f, width - rightClusterW - metrics::gutter());
    float const rightDivX     = rightClusterX - divGap - 1.0f;
    float const clusterW      = unit * 4.0f + clusterGap * 3.0f;
    float const clusterX      = rightDivX - divGap - clusterW;
    float const midDivX       = clusterX - divGap - 1.0f;
    float const historyW      = unit * 2.0f + clusterGap;
    float const historyX      = midDivX - divGap - historyW;
    float const leftDivX      = historyX - divGap - 1.0f;

    drawTransportGroup(
        ctx,
        height,
        width,
        timeRight + metrics::gutter() * 2.0f,
        leftDivX - metrics::gutter(),
        rightClusterX - metrics::gutter()
    );
    float const transportRight = ImGui::GetItemRectMax().x - layout.fullMin.x;
    auto*       childDrawList  = ImGui::GetWindowDrawList();
    float const divPad         = 6.0f * scale;

    if (leftDivX >= transportRight + metrics::gutter()) {
        childDrawList->AddLine(
            {layout.fullMin.x + leftDivX, layout.fullMin.y + divPad},
            {layout.fullMin.x + leftDivX, layout.titleBottom - divPad},
            theme::kLine,
            1.0f
        );

        std::string const undoTooltip =
            ((ctx.state.canUndo && !ctx.state.undoLabel.empty())
                 ? "playback.refactorEditor.menu.undoAction"_tr(translateHistoryLabel(ctx.state.undoLabel))
                 : "playback.refactorEditor.menu.undo"_tr())
            + " (" + input::KeyMap::displayString(input::EditorKeybind::Undo) + ")";
        std::string const redoTooltip =
            ((ctx.state.canRedo && !ctx.state.redoLabel.empty())
                 ? "playback.refactorEditor.menu.redoAction"_tr(translateHistoryLabel(ctx.state.redoLabel))
                 : "playback.refactorEditor.menu.redo"_tr())
            + " (" + input::KeyMap::displayString(input::EditorKeybind::Redo) + ")";

        ImGui::SetCursorPos({historyX, rowY});
        if (iconButton("timeline-undo", ICON_UNDO, undoTooltip.c_str(), ctx.state.canUndo && !exportActive)) {
            ctx.commands.undo();
        }
        ImGui::SameLine(0.0f, clusterGap);
        if (iconButton("timeline-redo", ICON_REDO, redoTooltip.c_str(), ctx.state.canRedo && !exportActive)) {
            ctx.commands.redo();
        }

        childDrawList->AddLine(
            {layout.fullMin.x + midDivX, layout.fullMin.y + divPad},
            {layout.fullMin.x + midDivX, layout.titleBottom - divPad},
            theme::kLine,
            1.0f
        );

        int const playheadTick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        auto const markerExistsAt = [&](int tick) {
            return ctx.state.project && std::ranges::any_of(ctx.state.project->markers, [tick](auto const& marker) {
                       return marker.tick == tick;
                   });
        };

        ImGui::SetCursorPos({clusterX, rowY});
        if (iconButton(
                "timeline-split-clip",
                ICON_SPLIT,
                "playback.refactorEditor.timeline.splitClip"_tr().c_str(),
                !exportActive && canSplitClipAtPlayhead(ctx)
            )) {
            (void)splitClipAtPlayhead(ctx);
        }
        ImGui::SameLine(0.0f, clusterGap);
        if (iconButton(
                "timeline-add-keyframe",
                ICON_ADD_KEYFRAME,
                "playback.refactorEditor.timeline.addKeyframe"_tr().c_str(),
                canAddKeyframeAtPlayhead(ctx)
            )) {
            (void)addKeyframeAtPlayhead(ctx);
        }
        ImGui::SameLine(0.0f, clusterGap);
        if (iconButton(
                "timeline-add-marker",
                ICON_ADD_MARKER,
                "playback.refactorEditor.timeline.addMarker"_tr().c_str(),
                !exportActive && ctx.state.project != nullptr && !markerExistsAt(playheadTick)
            )) {
            (void)addMarkerAtPlayhead(ctx);
        }
        ImGui::SameLine(0.0f, clusterGap);
        if (iconButton(
                "timeline-delete",
                ICON_TRASH,
                "playback.refactorEditor.timeline.deleteSelection"_tr().c_str(),
                canDeleteSelection(ctx)
            )) {
            (void)deleteSelection(ctx);
        }
        childDrawList->AddLine(
            {layout.fullMin.x + rightDivX, layout.fullMin.y + divPad},
            {layout.fullMin.x + rightDivX, layout.titleBottom - divPad},
            theme::kLine,
            1.0f
        );
    }

    // Zooming lives on the range bar handles now; only snap and reset-to-fit stay in the right utility pair.
    ImGui::SetCursorPos({rightClusterX, rowY});
    if (widgets::vectorIconButton(
            "timeline-snap",
            widgets::VectorIcon::SnapMagnet,
            "playback.refactorEditor.timeline.snapTooltip"_tr().c_str(),
            mSnapEnabled
        )) {
        ctx.commands.setSnapEnabled(!mSnapEnabled);
    }
    ImGui::SameLine(0.0f, clusterGap);
    if (iconButton(
            "timeline-zoom-reset",
            ICON_RESET,
            "playback.refactorEditor.timeline.zoomReset"_tr().c_str(),
            mZoomScale > kMinZoomScale + 0.001f || mScrollX > 0.5f
        ))
        resetZoom();
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void TimelinePanel::drawSceneTabs(PanelContext const& ctx, Layout const& layout, bool allowInput) {
    auto const project = ctx.state.project;
    if (!project) return;

    auto*       drawList = ImGui::GetWindowDrawList();
    float const top      = layout.titleBottom;
    float const bottom   = layout.sceneTabBottom;
    float const height   = bottom - top;
    float const width    = layout.fullMax.x - layout.fullMin.x;
    ImU32 const barBg    = IM_COL32(0x16, 0x16, 0x18, 0xff);
    drawList->AddRectFilled({layout.fullMin.x, top}, {layout.fullMax.x, bottom}, barBg);
    drawList->AddLine({layout.fullMin.x, bottom}, {layout.fullMax.x, bottom}, theme::kBorder);

    float const uiScale    = metrics::scale();
    float const padX       = 10.0f * uiScale;
    float const closeW     = 12.0f * uiScale;
    float const closeGap   = 4.0f * uiScale;
    bool const  canClose   = project->scenes.size() > 1;
    float       totalTabsW = 0.0f;
    for (auto const& scene : project->scenes) {
        ImVec2 const textSize = ImGui::CalcTextSize(scene.name.c_str());
        totalTabsW += std::max(64.0f * uiScale, textSize.x + padX * 2.0f + (canClose ? (closeGap + closeW) : 0.0f));
    }

    float const addSize  = std::max(18.0f * uiScale, height - 4.0f * uiScale);
    float const addPad   = metrics::gutter() * 0.5f;
    float const helpSize = addSize;
    float const helpPad  = metrics::gutter() * 0.75f;
    float const maxTabsW = std::max(40.0f, width - addSize - addPad * 2.0f - helpSize - helpPad * 2.0f);
    float const tabsW    = std::min(totalTabsW, maxTabsW);

    ImGui::SetCursorScreenPos({layout.fullMin.x, top});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild("##TimelineSceneTabs", {tabsW, height}, false, ImGuiWindowFlags_NoScrollbar);
    auto*  tabDrawList = ImGui::GetWindowDrawList();
    bool   openMenu    = false;
    ImVec2 menuMin{};
    ImVec2 menuMax{};

    float cursorX = 0.0f;
    for (size_t i = 0; i < project->scenes.size(); ++i) {
        auto const&  scene    = project->scenes[i];
        bool const   active   = scene.id == project->activeSceneId;
        ImVec2 const textSize = ImGui::CalcTextSize(scene.name.c_str());
        float const  tabW =
            std::max(64.0f * uiScale, textSize.x + padX * 2.0f + (canClose ? (closeGap + closeW) : 0.0f));

        ImVec2 const tabMin{layout.fullMin.x + cursorX - ImGui::GetScrollX(), top};
        ImVec2 const tabMax{tabMin.x + tabW, bottom};
        ImGui::SetCursorPos({cursorX, 0.0f});
        ImGui::PushID(scene.id.c_str());
        ImGui::InvisibleButton("##scene-tab", {tabW, height});
        bool const   tabHovered = allowInput && ImGui::IsItemHovered();
        ImVec2 const mouse      = ImGui::GetMousePos();
        ImVec2 const closeMin{tabMax.x - padX * 0.6f - closeW, top + (height - closeW) * 0.5f};
        ImVec2 const closeMax{closeMin.x + closeW, closeMin.y + closeW};
        bool const   overClose = canClose && tabHovered && contains(closeMin, closeMax, mouse);

        if (allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            if (overClose) {
                EditorAction action{EditorActionType::DeleteScene};
                action.id = scene.id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            } else if (!active) {
                EditorAction action{EditorActionType::SwitchScene};
                action.id = scene.id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        if (allowInput && tabHovered && !overClose && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            mSceneMenuId = scene.id;
            mSceneRenameId.clear();
            mFocusSceneRename = true;
            menuMin           = tabMin;
            menuMax           = tabMax;
            openMenu          = true;
        }
        if (allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            mSceneMenuId = scene.id;
            mSceneRenameId.clear();
            mFocusSceneRename = false;
            menuMin           = tabMin;
            menuMax           = tabMax;
            openMenu          = true;
        }
        ImGui::PopID();

        ImU32 const bg = active ? IM_COL32(0x21, 0x22, 0x26, 0xff) : (tabHovered ? theme::kButtonHover : barBg);
        tabDrawList->AddRectFilled(tabMin, tabMax, bg);
        tabDrawList->AddLine(
            {tabMax.x, active ? top : top + 4.0f * uiScale},
            {tabMax.x, active ? bottom : bottom - 4.0f * uiScale},
            theme::kBorder
        );
        if (active) {
            tabDrawList->AddRectFilled({tabMin.x, top}, {tabMax.x, top + 2.0f * uiScale}, theme::kAccent);
        }

        float const  textY = widgets::textYForCentre((top + bottom) * 0.5f, scene.name.c_str());
        ImVec4 const clip{tabMin.x + 2.0f, top, (canClose ? closeMin.x - 2.0f : tabMax.x - 2.0f), bottom};
        tabDrawList->AddText(
            nullptr,
            0.0f,
            {tabMin.x + padX, textY},
            active ? theme::kText : (tabHovered ? theme::kText : theme::kTextDim),
            scene.name.c_str(),
            nullptr,
            0.0f,
            &clip
        );

        if (canClose && (active || tabHovered)) {
            drawCompactIconAtCentre(
                tabDrawList,
                ICON_CLOSE,
                {(closeMin.x + closeMax.x) * 0.5f, (closeMin.y + closeMax.y) * 0.5f},
                11.0f * uiScale,
                overClose ? theme::kIconHighlight : theme::kTextDim
            );
        }

        cursorX += tabW;
    }
    if (allowInput && ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f) {
        ImGui::SetScrollX(
            std::clamp(ImGui::GetScrollX() - ImGui::GetIO().MouseWheel * 40.0f, 0.0f, ImGui::GetScrollMaxX())
        );
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    if (openMenu) {
        widgets::openAnchoredPopup("##timeline-scene-menu", menuMin, menuMax);
    }

    bool const   canAddScene = allowInput && !exporting::isExportActive(ctx.state.exportStatus.state);
    ImVec2 const addPos{layout.fullMin.x + tabsW + addPad, top + std::max(0.0f, (height - addSize) * 0.5f)};
    ImGui::SetCursorScreenPos(addPos);
    ImGui::BeginDisabled(!canAddScene);
    if (ImGui::InvisibleButton("timeline-add-scene", {addSize, addSize}) && canAddScene) {
        ctx.submitAction({EditorActionType::AddScene});
    }
    bool const addHovered = canAddScene && ImGui::IsItemHovered();
    bool const addHeld    = canAddScene && ImGui::IsItemActive();
    ImGui::EndDisabled();
    if (addHovered || addHeld) {
        drawList->AddRectFilled(
            addPos,
            {addPos.x + addSize, addPos.y + addSize},
            addHeld ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xa0),
            3.0f * uiScale
        );
    }
    drawCompactIconAtCentre(
        drawList,
        ICON_ADD,
        {addPos.x + addSize * 0.5f, addPos.y + addSize * 0.5f},
        std::round(metrics::font() * 0.92f),
        !canAddScene ? theme::kTextDim : (addHovered ? theme::kIconHighlight : theme::kIconInactive)
    );
    widgets::itemTooltip("playback.refactorEditor.timeline.addScene"_tr().c_str());

    float const addEndX      = layout.fullMin.x + tabsW + addPad + addSize + addPad;
    float const helpX        = layout.fullMax.x - helpPad - helpSize;
    float const helpY        = top + (height - helpSize) * 0.5f;
    float const summaryRight = helpX - 6.0f * uiScale;
    float const remainW      = summaryRight - addEndX;
    if (remainW >= 140.0f * uiScale) {
        static std::vector<int> const emptyTransitions;
        auto const&                   transitions =
            ctx.state.cameraTimeline ? ctx.state.cameraTimeline->dimensionTransitionTicks() : emptyTransitions;
        auto const enabledSlices = state::editing::ClipOps::collectCompositedSlices(*project, true, transitions);
        auto const allSlices     = state::editing::ClipOps::collectCompositedSlices(*project, false, transitions);
        std::vector<std::pair<int, int>> sliceKeys;
        sliceKeys.reserve(enabledSlices.size());
        for (auto const& slice : enabledSlices) {
            sliceKeys.emplace_back(slice.inTick, slice.outTick);
        }
        bool const cacheHit = mOutputDurationCache.valid && mOutputDurationCache.totalTicks == project->totalTicks
                           && mOutputDurationCache.camerasEmpty == project->cameras.empty()
                           && mOutputDurationCache.slices == sliceKeys
                           && speedTrackEquals(mOutputDurationCache.speedTrack, project->speedTrack)
                           && mOutputDurationCache.timelapseTrack.enabled == project->timelapseTrack.enabled
                           && mOutputDurationCache.timelapseTrack.keysByTick == project->timelapseTrack.keysByTick;
        double outputSeconds = mOutputDurationCache.outputSeconds;
        if (!cacheHit) {
            keyframe::SpeedTimeMapping const mapping(*project, project->cameras.empty() ? project->totalTicks : 0);
            outputSeconds                       = mapping.totalOutputSecondsForEnabledSlices(*project);
            mOutputDurationCache.valid          = true;
            mOutputDurationCache.totalTicks     = project->totalTicks;
            mOutputDurationCache.camerasEmpty   = project->cameras.empty();
            mOutputDurationCache.speedTrack     = project->speedTrack;
            mOutputDurationCache.timelapseTrack = project->timelapseTrack;
            mOutputDurationCache.slices         = std::move(sliceKeys);
            mOutputDurationCache.outputSeconds  = outputSeconds;
        }
        char durBuf[32]{};
        if (outputSeconds >= 60.0) {
            int const    mins = static_cast<int>(outputSeconds) / 60;
            double const rem  = outputSeconds - static_cast<double>(mins * 60);
            std::snprintf(durBuf, sizeof(durBuf), "%d:%04.1f", mins, rem);
        } else {
            std::snprintf(durBuf, sizeof(durBuf), "%.1fs", outputSeconds);
        }
        std::string const summaryText = "playback.refactorEditor.timeline.sceneSummaryWithTracks"_tr(
            project->cameras.size(),
            enabledSlices.size(),
            allSlices.size(),
            durBuf
        );
        float const   summaryFont = std::max(11.0f, std::round(metrics::font() * 0.86f));
        ImFont* const font        = ImGui::GetFont();
        ImVec2 const  summarySize = font->CalcTextSizeA(summaryFont, FLT_MAX, 0.0f, summaryText.c_str());
        float const   textX       = std::max(addEndX, summaryRight - summarySize.x);
        float const   textY       = std::floor((top + bottom - summarySize.y) * 0.5f + 0.5f);
        ImVec4 const  clipRect{addEndX, top, summaryRight, bottom};
        drawList->AddText(
            font,
            summaryFont,
            {textX, textY},
            theme::kTextDim,
            summaryText.c_str(),
            nullptr,
            0.0f,
            &clipRect
        );
    }

    if (helpX >= addEndX) {
        ImVec2 const helpPos{helpX, helpY};
        ImGui::SetCursorScreenPos(helpPos);
        ImGui::InvisibleButton("##timeline-help", {helpSize, helpSize});
        bool const helpHovered = allowInput && ImGui::IsItemHovered();
        if (helpHovered) {
            drawList->AddRectFilled(
                helpPos,
                {helpPos.x + helpSize, helpPos.y + helpSize},
                theme::withAlpha(theme::kButtonHover, 0xa0),
                3.0f * uiScale
            );
        }
        drawCompactIconAtCentre(
            drawList,
            ICON_HELP,
            {helpPos.x + helpSize * 0.5f, helpPos.y + helpSize * 0.5f},
            std::round(metrics::font() * 0.90f),
            helpHovered ? theme::kIconHighlight : theme::kTextDim
        );
        widgets::itemTooltip("playback.refactorEditor.timeline.transportHelp"_tr().c_str());
    }
}

void TimelinePanel::drawToolStrip(PanelContext const& ctx, Layout const& layout, bool allowInput) {
    (void)ctx;
    auto*       drawList = ImGui::GetWindowDrawList();
    float const scale    = metrics::scale();
    float const stripW   = layout.toolStripRight - layout.fullMin.x;
    drawList->AddRectFilled(
        {layout.fullMin.x, layout.rulerTop},
        {layout.toolStripRight, layout.bodyBottom},
        theme::kBgHeader
    );
    drawList
        ->AddLine({layout.toolStripRight, layout.rulerTop}, {layout.toolStripRight, layout.bodyBottom}, theme::kLine);
    drawList->AddLine({layout.fullMin.x, layout.bodyTop}, {layout.toolStripRight, layout.bodyTop}, theme::kLine);

    // Top cell aligned with ruler/track-controls: compact active tool shortcut badge pill.
    {
        input::EditorKeybind const activeBind =
            mTool == TimelineTool::BoxSelect
                ? input::EditorKeybind::BoxSelectTool
                : (mTool == TimelineTool::Razor ? input::EditorKeybind::RazorTool
                                                : (mTool == TimelineTool::Pen ? input::EditorKeybind::PenTool
                                                                              : input::EditorKeybind::SelectTool));
        std::string keyText = input::KeyMap::displayString(activeBind);
        if (keyText.empty()) {
            keyText = mTool == TimelineTool::BoxSelect
                        ? "B"
                        : (mTool == TimelineTool::Razor ? "C" : (mTool == TimelineTool::Pen ? "P" : "V"));
        } else if (keyText.size() > 2) {
            keyText.resize(2);
        }
        float const   badgeFont = std::max(10.0f, std::round(metrics::font() * 0.72f));
        ImFont* const font      = ImGui::GetFont();
        ImVec2 const  keySize   = font->CalcTextSizeA(badgeFont, FLT_MAX, 0.0f, keyText.c_str());
        float const   chipW     = std::max(16.0f * scale, keySize.x + 7.0f * scale);
        float const   chipH     = std::max(14.0f * scale, layout.headerHeight - 7.0f * scale);
        float const   chipX     = layout.fullMin.x + (stripW - chipW) * 0.5f;
        float const   chipY     = layout.rulerTop + (layout.headerHeight - chipH) * 0.5f;
        drawList->AddRectFilled({chipX, chipY}, {chipX + chipW, chipY + chipH}, theme::kInputBg, 3.0f * scale);
        drawList->AddRect({chipX, chipY}, {chipX + chipW, chipY + chipH}, theme::kBorder, 3.0f * scale, 0, 1.0f);
        drawList->AddText(
            font,
            badgeFont,
            {chipX + (chipW - keySize.x) * 0.5f, std::floor(chipY + (chipH - keySize.y) * 0.5f + 0.5f)},
            theme::kAccent,
            keyText.c_str()
        );
    }

    ImGui::SetCursorScreenPos({layout.fullMin.x, layout.rulerTop});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##TimelineToolStrip",
        {stripW, layout.bodyBottom - layout.rulerTop},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    auto*       stripDrawList = ImGui::GetWindowDrawList();
    float const availBodyH    = std::max(54.0f, layout.bodyBottom - layout.bodyTop - 8.0f * scale);
    float const maxBtnForH    = std::max(18.0f, std::floor((availBodyH - 9.0f * scale) / 4.0f));
    float const btnSize =
        std::min({std::round(metrics::iconButton() * 0.92f), std::max(18.0f, stripW - 5.0f * scale), maxBtnForH});
    float const padX          = std::max(0.0f, (stripW - btnSize) * 0.5f);
    float const padTop        = layout.headerHeight + 4.0f * scale;
    float const stepY         = btnSize + 3.0f * scale;

    auto const toolStripButton =
        [&](char const* id, ImVec2 const& pos, bool active, char const* tooltip, auto&& drawGlyph) {
            ImGui::SetCursorPos(pos);
            ImVec2 const origin  = ImGui::GetCursorScreenPos();
            bool const   clicked = ImGui::InvisibleButton(id, {btnSize, btnSize});
            bool const   hovered = allowInput && ImGui::IsItemHovered();
            if (active) {
                stripDrawList->AddRectFilled(
                    origin,
                    {origin.x + btnSize, origin.y + btnSize},
                    theme::withAlpha(theme::kAccent, 0x38),
                    4.0f * scale
                );
                float const barW      = 2.5f * scale;
                float const barInsetY = 4.0f * scale;
                stripDrawList->AddRectFilled(
                    {origin.x, origin.y + barInsetY},
                    {origin.x + barW, origin.y + btnSize - barInsetY},
                    theme::kAccent,
                    1.5f * scale
                );
            } else if (hovered) {
                stripDrawList->AddRectFilled(
                    origin,
                    {origin.x + btnSize, origin.y + btnSize},
                    theme::kButtonHover,
                    4.0f * scale
                );
            }
            ImU32 const iconCol =
                active ? theme::kIconHighlight : (hovered ? theme::kIconActive : theme::kIconInactive);
            drawGlyph(ImVec2{origin.x + btnSize * 0.5f, origin.y + btnSize * 0.5f}, iconCol);
            widgets::itemTooltip(tooltip);
            return clicked && allowInput;
        };

    std::string const selectTip = "playback.refactorEditor.timeline.toolSelect"_tr() + " ("
                                + input::KeyMap::displayString(input::EditorKeybind::SelectTool) + ")";
    std::string const boxSelectTip = "playback.refactorEditor.timeline.toolBoxSelect"_tr() + " ("
                                   + input::KeyMap::displayString(input::EditorKeybind::BoxSelectTool) + ")";
    std::string const razorTip = "playback.refactorEditor.timeline.toolRazor"_tr() + " ("
                               + input::KeyMap::displayString(input::EditorKeybind::RazorTool) + ")";
    std::string const penTip = "playback.refactorEditor.timeline.toolPen"_tr() + " ("
                             + input::KeyMap::displayString(input::EditorKeybind::PenTool) + ")";

    if (toolStripButton(
            "timeline-tool-select",
            {padX, padTop},
            mTool == TimelineTool::Select,
            selectTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::SelectCursor);
            }
        )) {
        mTool = TimelineTool::Select;
    }
    if (toolStripButton(
            "timeline-tool-box-select",
            {padX, padTop + stepY},
            mTool == TimelineTool::BoxSelect,
            boxSelectTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::BoxSelect);
            }
        )) {
        mTool = TimelineTool::BoxSelect;
    }
    if (toolStripButton(
            "timeline-tool-razor",
            {padX, padTop + stepY * 2.0f},
            mTool == TimelineTool::Razor,
            razorTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                drawCompactIconAtCentre(stripDrawList, ICON_SPLIT, centre, std::round(metrics::font() * 1.05f), col);
            }
        )) {
        mTool = TimelineTool::Razor;
    }
    if (toolStripButton(
            "timeline-tool-pen",
            {padX, padTop + stepY * 3.0f},
            mTool == TimelineTool::Pen,
            penTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::PenTool);
            }
        )) {
        mTool = TimelineTool::Pen;
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void TimelinePanel::drawTrackHeaders(PanelContext const& ctx, Layout const& layout, bool allowInput) {
    auto const  project  = ctx.state.project;
    auto*       drawList = ImGui::GetWindowDrawList();
    float const scale    = metrics::scale();
    float const listLeft = layout.listLeft;
    float const listW    = layout.listWidth;

    drawList
        ->AddRectFilled({listLeft, layout.rulerTop}, {listLeft + listW, layout.bodyBottom}, theme::kTimelineSidebar);

    ImGui::SetCursorScreenPos({listLeft, layout.rulerTop});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##TimelineTrackControls",
        {listW, layout.bodyTop - layout.rulerTop},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    auto*       ctrlDrawList     = ImGui::GetWindowDrawList();
    float const btnSize          = std::min(layout.headerHeight - 5.0f * scale, std::round(20.0f * scale));
    float const btnY             = std::max(0.0f, (layout.headerHeight - btnSize) * 0.5f);
    float const padX             = metrics::gutter() * 0.5f;
    float const gap              = metrics::gutter() * 0.5f;
    bool        openAddTrackMenu = false;
    ImVec2      addMenuMin{};
    ImVec2      addMenuMax{};
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {5.0f * scale, 1.5f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale);
    // The input is frame-height, not button-height; centre it on the same line as the add button.
    ImGui::SetCursorPos({padX, std::max(0.0f, (layout.headerHeight - ImGui::GetFrameHeight()) * 0.5f)});
    char search[128]{};
    std::snprintf(search, sizeof(search), "%s", mTrackSearch.c_str());
    float const searchW = std::max(32.0f, ImGui::GetContentRegionAvail().x - btnSize - gap - padX);
    ImGui::SetNextItemWidth(searchW);
    if (ImGui::InputTextWithHint(
            "##timeline-search",
            "playback.refactorEditor.timeline.searchTracks"_tr().c_str(),
            search,
            sizeof(search)
        )) {
        mTrackSearch = search;
    }
    ImGui::PopStyleVar(2);
    ImGui::SameLine(0.0f, gap);
    ImGui::SetCursorPosY(btnY);
    {
        ImVec2 const addOrigin = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("timeline-add", {btnSize, btnSize}) && allowInput) {
            openAddTrackMenu = true;
            addMenuMin       = ImGui::GetItemRectMin();
            addMenuMax       = ImGui::GetItemRectMax();
        }
        bool const hovered = allowInput && ImGui::IsItemHovered();
        bool const held    = allowInput && ImGui::IsItemActive();
        if (hovered || held) {
            ctrlDrawList->AddRectFilled(
                addOrigin,
                {addOrigin.x + btnSize, addOrigin.y + btnSize},
                held ? theme::kButtonActive : theme::kButtonHover,
                3.0f * scale
            );
        }
        drawCompactIconAtCentre(
            ctrlDrawList,
            ICON_ADD,
            {addOrigin.x + btnSize * 0.5f, addOrigin.y + btnSize * 0.5f},
            std::round(metrics::font() * 0.92f),
            hovered ? theme::kIconHighlight : theme::kIconInactive
        );
        widgets::itemTooltip("playback.refactorEditor.timeline.addTrack"_tr().c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (openAddTrackMenu) {
        widgets::openAnchoredPopup("##timeline-add-track-menu", addMenuMin, addMenuMax);
    }
    drawList->AddLine({listLeft, layout.bodyTop}, {listLeft + listW, layout.bodyTop}, theme::kLine);

    ImGui::SetCursorScreenPos({listLeft, layout.camerasTop});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##TimelineTrackList",
        {listW, std::max(1.0f, layout.bodyBottom - layout.camerasTop)},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    drawList->PushClipRect({listLeft, layout.camerasTop}, {listLeft + listW, layout.bodyBottom}, true);
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) mTrackDragCancelled = false;

    auto const* selectedCamera       = ctx.selection.getAs<state::editing::model::SelectedCamera>();
    auto const* selectedKeyframe     = ctx.selection.getAs<state::editing::model::SelectedKeyframe>();
    auto const  selectedAudioTrackId = ctx.selection.selectedAudioTrackId();
    auto const  selectedAudioClip    = ctx.selection.selectedAudioClip();
    std::string selectedClipCameraId;
    if (project) {
        if (auto const* selectedClip = ctx.selection.getAs<state::editing::model::SelectedClip>()) {
            if (auto const hit = state::editing::ClipOps::findClipWithCamera(*project, selectedClip->clipId)) {
                selectedClipCameraId = hit.camera->id;
            }
        }
    }
    bool   openTrackMenu = false;
    ImVec2 trackMenuMin{};
    ImVec2 trackMenuMax{};
    bool   openSpeedMenu = false;
    ImVec2 speedMenuMin{};
    ImVec2 speedMenuMax{};
    bool   openFreezeMenu = false;
    ImVec2 freezeMenuMin{};
    ImVec2 freezeMenuMax{};
    bool   openTimelapseMenu = false;
    ImVec2 timelapseMenuMin{};
    ImVec2 timelapseMenuMax{};
    bool   openTimeOfDayMenu = false;
    ImVec2 timeOfDayMenuMin{};
    ImVec2 timeOfDayMenuMax{};
    bool   openWeatherMenu = false;
    ImVec2 weatherMenuMin{};
    ImVec2 weatherMenuMax{};
    bool   openAudioMenu = false;
    ImVec2 audioMenuMin{};
    ImVec2 audioMenuMax{};
    float  rowY = layout.camerasTop - mScrollY;
    for (auto const& row : mTrackTree.rows()) {
        float const rowBottom = rowY + row.height;
        if (rowBottom < layout.camerasTop || rowY > layout.bodyBottom) {
            rowY = rowBottom;
            continue;
        }
        bool const isSpeedRow     = row.kind == TrackRowKind::Speed;
        bool const isFreezeRow    = row.kind == TrackRowKind::Freeze;
        bool const isTimelapseRow = row.kind == TrackRowKind::Timelapse;
        bool const isTimeOfDayRow = row.kind == TrackRowKind::TimeOfDay;
        bool const isWeatherRow   = row.kind == TrackRowKind::Weather;
        bool const isAudioRow     = row.kind == TrackRowKind::Audio;
        bool const isSpecialRow   = isSpeedRow || isFreezeRow || isTimelapseRow || isTimeOfDayRow || isWeatherRow;
        bool const selected =
            isSpeedRow ? (ctx.selection.isSpeedTrackSelected() || ctx.selection.selectedSpeedKeyframe().has_value())
            : isFreezeRow
                ? (ctx.selection.isFreezeTrackSelected() || ctx.selection.selectedFreezeKeyframe().has_value())
            : isTimelapseRow
                ? (ctx.selection.isTimelapseTrackSelected() || ctx.selection.selectedTimelapseKeyframe().has_value())
            : isTimeOfDayRow
                ? (ctx.selection.isTimeOfDayTrackSelected() || !ctx.selection.selectedTimeOfDayKeyframes().empty())
            : isWeatherRow
                ? (ctx.selection.isWeatherTrackSelected() || !ctx.selection.selectedWeatherKeyframes().empty())
            : isAudioRow ? ((selectedAudioTrackId && *selectedAudioTrackId == row.id)
                            || (selectedAudioClip && selectedAudioClip->trackId == row.id))
                         : (!row.cameraId.empty()
                            && ((selectedCamera && selectedCamera->cameraId == row.cameraId)
                                || (selectedKeyframe && selectedKeyframe->trackId == row.cameraId)
                                || (!selectedClipCameraId.empty() && selectedClipCameraId == row.cameraId)));

        ImGui::SetCursorScreenPos({listLeft, rowY});
        ImGui::InvisibleButton(("##track-row-" + row.id).c_str(), {listW, row.height});
        bool const  hovered         = allowInput && ImGui::IsItemHovered();
        bool const  clicked         = allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Left);
        bool const  rowRightClicked = allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Right);
        bool const  rowActive       = ImGui::IsItemActive();
        bool const  rowStationary   = hovered && ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary);
        float const selectedAmount  = mAnimator.animate("row-selected", row.id, selected ? 1.0f : 0.0f);
        float const hoverAmount     = mAnimator.animate("row-hover", row.id, hovered ? 1.0f : 0.0f);
        float const highlight       = std::max(selectedAmount, hoverAmount);
        if (highlight > 0.0f) {
            drawList->AddRectFilled(
                {listLeft, rowY},
                {listLeft + listW, rowBottom},
                lerpColor(theme::kTimelineSidebar, theme::kRowHighlight, highlight)
            );
        }
        drawList->AddLine({listLeft, rowBottom}, {listLeft + listW, rowBottom}, IM_COL32(0x25, 0x25, 0x28, 0xff));

        ImU32 const baseSwatch = isSpeedRow     ? theme::kSpeedFast
                               : isFreezeRow    ? kFreezeAccent
                               : isTimelapseRow ? kTimelapseAccent
                               : isTimeOfDayRow ? kTimeOfDayAccent
                               : isWeatherRow   ? kWeatherAccent
                               : isAudioRow     ? kAudioAccent
                                                : theme::trackColor(row.cameraIndex);
        ImU32 const swatch     = row.enabled ? baseSwatch : theme::kTrackDisabled;
        float const swatchPadX = 2.0f * scale;
        float const swatchPadY = 4.0f * scale;
        drawList->AddRectFilled(
            {listLeft + swatchPadX, rowY + swatchPadY},
            {listLeft + swatchPadX + metrics::trackSwatch(), rowBottom - swatchPadY},
            lerpColor(theme::withAlpha(swatch, 0x99), swatch, selectedAmount),
            1.5f * scale
        );

        float const indent = swatchPadX + metrics::trackSwatch() + metrics::gutter();
        float       labelX = listLeft + indent;

        ImU32 const textColor = row.enabled ? theme::kText : theme::kTextDim;
        ImU32 const iconColor =
            isSpeedRow
                ? (row.enabled ? theme::kSpeedFast : theme::kTextDim)
                : (isFreezeRow
                       ? (row.enabled ? kFreezeAccent : theme::kTextDim)
                       : (isTimelapseRow
                              ? (row.enabled ? kTimelapseAccent : theme::kTextDim)
                              : (isTimeOfDayRow
                                     ? (row.enabled ? kTimeOfDayAccent : theme::kTextDim)
                                     : (isWeatherRow ? (row.enabled ? kWeatherAccent : theme::kTextDim)
                                                     : (isAudioRow ? (row.enabled ? kAudioAccent : theme::kTextDim)
                                                                   : textColor)))));
        std::string const& label     = row.name;
        // Text centres on the fractional row, then the icon centres on the text's optical middle.
        float const rowCentre = (rowY + rowBottom) * 0.5f;
        float const textY     = widgets::textYForCentre(rowCentre, label.c_str());
        float const iconBox   = metrics::iconGlyph();
        widgets::drawIconAtCentre(
            drawList,
            isSpeedRow
                ? ICON_CHEVRONS_RIGHT
                : (isFreezeRow ? ICON_FREEZE
                               : (isTimelapseRow
                                      ? ICON_TIMELAPSE
                                      : (isTimeOfDayRow ? ICON_CLOCK
                                                        : (isWeatherRow ? ICON_WEATHER
                                                                        : (isAudioRow ? ICON_AUDIO : ICON_CAMERA))))),
            {labelX + iconBox * 0.5f, widgets::textInkCentre(textY, label.c_str())},
            iconColor
        );
        labelX += iconBox + metrics::gutter() * 0.5f;

        float const controlWidth  = std::round(metrics::font() * 1.15f);
        float const eyeX          = listLeft + listW - controlWidth - metrics::gutter();
        float const muteX         = isAudioRow ? (eyeX - controlWidth - 2.0f * scale) : eyeX;
        float const lockX         = (isAudioRow ? muteX : eyeX) - controlWidth - 2.0f * scale;
        float const addX          = lockX - controlWidth - 2.0f * scale;
        bool const  showLock      = row.locked || hovered;
        bool const  hasAddControl = isSpecialRow || isAudioRow;
        float const controlsLeft  = hasAddControl ? addX : (showLock ? lockX : eyeX);
        float const rightLimit    = controlsLeft - 4.0f * scale;
        if (rightLimit > labelX) {
            std::string const elided =
                elideTextToWidth(ImGui::GetFont(), ImGui::GetFontSize(), label, rightLimit - labelX);
            ImVec4 const nameClip{labelX, rowY, rightLimit, rowBottom};
            drawList->AddText(nullptr, 0.0f, {labelX, textY}, textColor, elided.c_str(), nullptr, 0.0f, &nameClip);
        }

        ImVec2 const mouse        = ImGui::GetMousePos();
        int const    playheadTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
        bool const   canAddSpeedKey =
            isSpeedRow && project && !row.locked && !project->speedTrack.keysByTick.contains(playheadTick);
        bool const canAddFreezeKey =
            isFreezeRow && project && !row.locked && !project->freezeTrack.keysByTick.contains(playheadTick);
        bool const canAddTimelapseKey =
            isTimelapseRow && project && !row.locked && !project->timelapseTrack.keysByTick.contains(playheadTick);
        bool const canAddTimeOfDayKey =
            isTimeOfDayRow && project && !row.locked && !project->timeOfDayTrack.keysByTick.contains(playheadTick);
        bool const canAddWeatherKey =
            isWeatherRow && project && !row.locked && !project->weatherTrack.keysByTick.contains(playheadTick);
        bool const canAddAudioClip = isAudioRow && project && !row.locked;
        bool const canAddControl   = canAddSpeedKey || canAddFreezeKey || canAddTimelapseKey || canAddTimeOfDayKey
                                || canAddWeatherKey || canAddAudioClip;
        bool const addHovered =
            hasAddControl && allowInput && contains({addX, rowY}, {addX + controlWidth, rowBottom}, mouse);
        bool const muteHovered =
            isAudioRow && allowInput && contains({muteX, rowY}, {muteX + controlWidth, rowBottom}, mouse);
        bool const eyeHovered = allowInput && contains({eyeX, rowY}, {eyeX + controlWidth, rowBottom}, mouse);
        bool const lockHovered =
            allowInput && showLock && contains({lockX, rowY}, {lockX + controlWidth, rowBottom}, mouse);
        if (addHovered) {
            widgets::hoverTooltip((isFreezeRow      ? "playback.refactorEditor.freeze.addKeyframeAtPlayhead"_tr()
                                   : isTimelapseRow ? "playback.refactorEditor.timelapse.addKeyframeAtPlayhead"_tr()
                                   : isTimeOfDayRow ? "playback.refactorEditor.timeOfDay.addKeyframe"_tr()
                                   : isWeatherRow   ? "playback.refactorEditor.weather.addKeyframeAtPlayhead"_tr()
                                   : isAudioRow     ? "playback.refactorEditor.audio.addAudioAtPlayhead"_tr()
                                                    : "playback.refactorEditor.speed.addKeyframeAtPlayhead"_tr())
                                      .c_str());
        } else if (muteHovered) {
            widgets::hoverTooltip((row.muted ? "playback.refactorEditor.audio.unmuteTrack"_tr()
                                             : "playback.refactorEditor.audio.muteTrack"_tr())
                                      .c_str());
        } else if (eyeHovered) {
            widgets::hoverTooltip((row.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                               : "playback.refactorEditor.timeline.enableTrack"_tr())
                                      .c_str());
        } else if (lockHovered) {
            widgets::hoverTooltip((row.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                              : "playback.refactorEditor.timeline.lockTrack"_tr())
                                      .c_str());
        }
        if (allowInput && addHovered && canAddControl && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (isSpeedRow) {
                float const sampled = static_cast<float>(
                    keyframe::sampleSpeedTrackAt(project->speedTrack, static_cast<long double>(playheadTick))
                );
                EditorAction action{EditorActionType::AddSpeedKeyframe};
                action.tick       = playheadTick;
                action.speedValue = sampled;
                ctx.submitAction(std::move(action));
                queueSpeedKeyframeSelection(playheadTick);
                ctx.commands.showSelectionInspector();
            } else if (isFreezeRow) {
                addFreezeKeyframeAt(ctx, playheadTick);
            } else if (isTimelapseRow) {
                addTimelapseKeyframeAt(ctx, playheadTick);
            } else if (isTimeOfDayRow) {
                addTimeOfDayKeyframeAt(ctx, playheadTick);
            } else if (isWeatherRow) {
                addWeatherKeyframeAt(ctx, playheadTick);
            } else if (isAudioRow) {
                promptAndAddAudioClip(ctx, row.id, playheadTick);
            }
        } else if (allowInput && muteHovered && !row.locked && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            EditorAction action{EditorActionType::SetAudioTrackMuted};
            action.id    = row.id;
            action.value = !row.muted;
            ctx.submitAction(std::move(action));
        } else if (allowInput && eyeHovered && !(isAudioRow && row.locked)
                   && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (isSpeedRow) {
                EditorAction action{EditorActionType::SetSpeedTrackEnabled};
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else if (isFreezeRow) {
                EditorAction action{EditorActionType::SetFreezeTrackEnabled};
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else if (isTimelapseRow) {
                EditorAction action{EditorActionType::SetTimelapseTrackEnabled};
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else if (isTimeOfDayRow) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackEnabled};
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else if (isWeatherRow) {
                EditorAction action{EditorActionType::SetWeatherTrackEnabled};
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else if (isAudioRow) {
                EditorAction action{EditorActionType::SetAudioTrackEnabled};
                action.id    = row.id;
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            } else {
                EditorAction action{EditorActionType::SetCameraEnabled};
                action.id    = row.cameraId;
                action.value = !row.enabled;
                ctx.submitAction(std::move(action));
            }
        } else if (allowInput && lockHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (isSpeedRow) {
                EditorAction action{EditorActionType::SetSpeedTrackLocked};
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else if (isFreezeRow) {
                EditorAction action{EditorActionType::SetFreezeTrackLocked};
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else if (isTimelapseRow) {
                EditorAction action{EditorActionType::SetTimelapseTrackLocked};
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else if (isTimeOfDayRow) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackLocked};
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else if (isWeatherRow) {
                EditorAction action{EditorActionType::SetWeatherTrackLocked};
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else if (isAudioRow) {
                EditorAction action{EditorActionType::SetAudioTrackLocked};
                action.id    = row.id;
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            } else {
                EditorAction action{EditorActionType::SetCameraLocked};
                action.id    = row.cameraId;
                action.value = !row.locked;
                ctx.submitAction(std::move(action));
            }
        }

        float const controlGlyphSize = std::round(metrics::font() * 1.05f);
        if (hasAddControl) {
            ImU32 const addCol = canAddControl ? (addHovered ? theme::kIconHighlight : theme::kIconInactive)
                                               : theme::withAlpha(theme::kTextDim, 0x70);
            drawCompactIconAtCentre(
                drawList,
                ICON_ADD,
                {addX + controlWidth * 0.5f, rowCentre},
                controlGlyphSize,
                addCol
            );
        }
        if (isAudioRow) {
            ImU32 const muteCol =
                row.locked
                    ? (row.muted ? theme::withAlpha(theme::kWarning, 0x90) : theme::withAlpha(theme::kTextDim, 0x55))
                    : (row.muted
                           ? (muteHovered ? theme::kIconHighlight : theme::kWarning)
                           : (muteHovered ? theme::kIconHighlight : theme::withAlpha(theme::kIconInactive, 0x70)));
            drawCompactIconAtCentre(
                drawList,
                ICON_MUTE,
                {muteX + controlWidth * 0.5f, rowCentre},
                controlGlyphSize,
                muteCol
            );
        }
        char const* eyeIcon = row.enabled ? ICON_EYE : ICON_HIDE;
        ImU32 const eyeCol  = (isAudioRow && row.locked) ? theme::withAlpha(theme::kTextDim, 0x70)
                                                         : (eyeHovered ? theme::kIconHighlight : theme::kIconInactive);
        drawCompactIconAtCentre(drawList, eyeIcon, {eyeX + controlWidth * 0.5f, rowCentre}, controlGlyphSize, eyeCol);
        if (showLock) {
            ImU32 const lockCol =
                row.locked ? theme::kWarning
                           : (lockHovered ? theme::kIconHighlight : theme::withAlpha(theme::kIconInactive, 0x99));
            drawCompactIconAtCentre(
                drawList,
                ICON_LOCK,
                {lockX + controlWidth * 0.5f, rowCentre},
                controlGlyphSize,
                lockCol
            );
        }
        if (isSpeedRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectSpeedTrack();
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectSpeedTrack();
                ctx.commands.showSelectionInspector();
                mSpeedLaneMenuTick = -1;
                speedMenuMin       = ImGui::GetItemRectMin();
                speedMenuMax       = ImGui::GetItemRectMax();
                openSpeedMenu      = true;
            }
        } else if (isFreezeRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectFreezeTrack();
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectFreezeTrack();
                ctx.commands.showSelectionInspector();
                mFreezeLaneMenuTick = -1;
                freezeMenuMin       = ImGui::GetItemRectMin();
                freezeMenuMax       = ImGui::GetItemRectMax();
                openFreezeMenu      = true;
            }
        } else if (isTimelapseRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectTimelapseTrack();
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectTimelapseTrack();
                ctx.commands.showSelectionInspector();
                mTimelapseLaneMenuTick = -1;
                timelapseMenuMin       = ImGui::GetItemRectMin();
                timelapseMenuMax       = ImGui::GetItemRectMax();
                openTimelapseMenu      = true;
            }
        } else if (isTimeOfDayRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.commands.showSelectionInspector();
                mTimeOfDayLaneMenuTick = -1;
                timeOfDayMenuMin       = ImGui::GetItemRectMin();
                timeOfDayMenuMax       = ImGui::GetItemRectMax();
                openTimeOfDayMenu      = true;
            }
        } else if (isWeatherRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectWeatherTrack();
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectWeatherTrack();
                ctx.commands.showSelectionInspector();
                mWeatherLaneMenuTick = -1;
                weatherMenuMin       = ImGui::GetItemRectMin();
                weatherMenuMax       = ImGui::GetItemRectMax();
                openWeatherMenu      = true;
            }
        } else if (isAudioRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectAudioTrack(row.id);
                ctx.commands.showSelectionInspector();
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectAudioTrack(row.id);
                ctx.commands.showSelectionInspector();
                mAudioTrackMenuId  = row.id;
                mAudioLaneMenuTick = -1;
                audioMenuMin       = ImGui::GetItemRectMin();
                audioMenuMax       = ImGui::GetItemRectMax();
                openAudioMenu      = true;
            }
        } else {
            // Reordering changes which camera wins a tick, so it is only offered on the unfiltered list.
            if (allowInput && !mTrackDragCancelled && rowActive && mTrackDragCameraId.empty() && mTrackSearch.empty()
                && project && project->cameras.size() > 1 && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f * scale)
                && ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left].x < controlsLeft) {
                mTrackDragCameraId = row.cameraId;
            }
            if (rowStationary && !eyeHovered && !lockHovered && mTrackDragCameraId.empty() && project
                && project->cameras.size() > 1) {
                widgets::hoverTooltip("playback.refactorEditor.timeline.priorityHint"_tr().c_str());
            }
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.select(state::editing::model::SelectedCamera{row.cameraId});
                ctx.commands.showSelectionInspector();
                if (ctx.commands.isAutoPreviewEnabled()) {
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = row.cameraId;
                    ctx.submitAction(std::move(action));
                }
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.select(state::editing::model::SelectedCamera{row.cameraId});
                ctx.commands.showSelectionInspector();
                mTrackMenuCameraId = row.cameraId;
                trackMenuMin       = ImGui::GetItemRectMin();
                trackMenuMax       = ImGui::GetItemRectMax();
                openTrackMenu      = true;
            }
        }
        rowY = rowBottom;
    }
    if (!mTrackDragCameraId.empty()) {
        // The slot is the boundary before camera row `slot`; the camera lands where that boundary is.
        auto const& rows          = mTrackTree.rows();
        float const mouseY        = ImGui::GetMousePos().y;
        float       boundary      = layout.camerasTop - mScrollY;
        float       lineY         = boundary;
        int         slot          = 0;
        int         cameraCounter = 0;
        bool        initialized   = false;
        for (auto const& row : rows) {
            if (row.kind != TrackRowKind::Camera) {
                boundary += row.height;
                continue;
            }
            if (!initialized) {
                lineY       = boundary;
                initialized = true;
            }
            if (mouseY > boundary + row.height * 0.5f) {
                slot  = cameraCounter + 1;
                lineY = boundary + row.height;
            }
            ++cameraCounter;
            boundary += row.height;
        }
        float rowTop = layout.camerasTop - mScrollY;
        for (auto const& row : rows) {
            if (row.kind == TrackRowKind::Camera && row.cameraId == mTrackDragCameraId) {
                drawList->AddRectFilled(
                    {listLeft, rowTop},
                    {listLeft + listW, rowTop + row.height},
                    theme::withAlpha(theme::kAccent, 0x33)
                );
            }
            rowTop += row.height;
        }
        drawList->AddLine(
            {listLeft + metrics::trackSwatch(), lineY},
            {listLeft + listW, lineY},
            theme::kAccent,
            3.0f * metrics::scale()
        );
        if (!allowInput || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mTrackDragCameraId.clear();
            mTrackDragCancelled = true;
        } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (project) {
                auto const found =
                    std::ranges::find(project->cameras, mTrackDragCameraId, &state::editing::model::CameraEntity::id);
                if (found != project->cameras.end()) {
                    int const from = static_cast<int>(found - project->cameras.begin());
                    int const to   = slot <= from ? slot : slot - 1;
                    if (to != from) {
                        EditorAction action{EditorActionType::MoveCamera};
                        action.id   = mTrackDragCameraId;
                        action.kind = to;
                        ctx.submitAction(std::move(action));
                    }
                }
            }
            mTrackDragCameraId.clear();
        }
    }
    drawList->PopClipRect();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (openTrackMenu) {
        widgets::openAnchoredPopup("##timeline-track-menu", trackMenuMin, trackMenuMax);
    }
    if (openSpeedMenu) {
        widgets::openAnchoredPopup("##timeline-speed-menu", speedMenuMin, speedMenuMax);
    }
    if (openFreezeMenu) {
        widgets::openAnchoredPopup("##timeline-freeze-menu", freezeMenuMin, freezeMenuMax);
    }
    if (openTimelapseMenu) {
        widgets::openAnchoredPopup("##timeline-timelapse-menu", timelapseMenuMin, timelapseMenuMax);
    }
    if (openTimeOfDayMenu) {
        widgets::openAnchoredPopup("##timeline-time-of-day-menu", timeOfDayMenuMin, timeOfDayMenuMax);
    }
    if (openWeatherMenu) {
        widgets::openAnchoredPopup("##weather-lane-menu", weatherMenuMin, weatherMenuMax);
    }
    if (openAudioMenu) {
        widgets::openAnchoredPopup("##timeline-audio-menu", audioMenuMin, audioMenuMax);
    }

    drawList->AddLine({listLeft + listW, layout.rulerTop}, {listLeft + listW, layout.bodyBottom}, theme::kLine);
}

void TimelinePanel::drawRuler(
    PanelContext const&  ctx,
    Layout const&        layout,
    TimelineScale const& scale,
    int                  displayTick
) {
    auto const&   state         = ctx.state;
    auto*         drawList      = ImGui::GetWindowDrawList();
    float const   uiScale       = metrics::scale();
    float const   labelFontSize = std::max(10.5f, std::round(metrics::font() * 0.76f));
    ImFont* const font          = ImGui::GetFont();
    drawList->AddRectFilled(
        {layout.canvasLeft, layout.rulerTop},
        {layout.fullMax.x, layout.bodyTop},
        theme::kTimelineRuler
    );
    drawList->AddLine({layout.canvasLeft, layout.bodyTop}, {layout.fullMax.x, layout.bodyTop}, theme::kLine);

    auto const playheadBadge = computePlayheadBadge(
        layout.canvasLeft,
        layout.fullMax.x,
        layout.rulerTop,
        layout.headerHeight,
        scale,
        displayTick
    );
    int const   majorStep     = computeMajorTickStep(scale.pixelsPerTick, labelFontSize, state.totalTicks);
    int const   minorStep     = std::max(1, majorStep / 5);
    int const   firstTick     = scale.firstVisibleTick(minorStep);
    float const rulerBaseline = layout.bodyTop - 1.0f;
    float       lastLabelEnd  = layout.canvasLeft - 6.0f * uiScale;
    for (int tick = firstTick; tick <= state.totalTicks; tick += minorStep) {
        float const x = scale.xAt(static_cast<float>(tick));
        if (x < layout.canvasLeft || x > layout.fullMax.x) continue;
        bool const  major      = tick % majorStep == 0;
        float const tickHeight = (major ? 6.5f : 3.5f) * uiScale;
        drawList->AddLine(
            {x, rulerBaseline - tickHeight},
            {x, rulerBaseline},
            major ? theme::kRulerMajor : theme::kRulerMinor
        );
        if (!major) continue;
        std::string const label      = formatTickCompact(tick);
        float const       labelWidth = font->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, label.c_str()).x;
        float const       labelX     = x + 3.0f * uiScale;
        float const       labelY           = layout.rulerTop + 2.0f * uiScale;
        float const       clearPad         = 3.0f * uiScale;
        bool const        overlapsPlayhead = labelX + labelWidth > playheadBadge.badgeX - clearPad
                                   && labelX < playheadBadge.badgeX + playheadBadge.badgeW + clearPad;
        // Skip instead of clamping into place; clamping stacks labels on top of each other at the edges.
        if (!overlapsPlayhead && labelX >= lastLabelEnd + 6.0f * uiScale
            && labelX + labelWidth <= layout.fullMax.x - 4.0f * uiScale) {
            drawList->AddText(font, labelFontSize, {labelX, labelY}, theme::kTextDim, label.c_str());
            lastLabelEnd = labelX + labelWidth;
        }
    }
}

void TimelinePanel::drawTrackGrid(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale) {
    auto const& state         = ctx.state;
    auto*       drawList      = ImGui::GetWindowDrawList();
    float const labelFontSize = std::max(10.5f, std::round(metrics::font() * 0.76f));
    int const   majorStep     = computeMajorTickStep(scale.pixelsPerTick, labelFontSize, state.totalTicks);
    for (int tick = scale.firstVisibleTick(majorStep); tick <= state.totalTicks; tick += majorStep) {
        float const x = scale.xAt(static_cast<float>(tick));
        if (x < layout.canvasLeft || x > layout.fullMax.x) continue;
        drawList->AddLine({x, layout.bodyTop}, {x, layout.bodyBottom}, theme::kTrackGrid);
    }
}

void TimelinePanel::drawExportRange(
    PanelContext const&  ctx,
    Layout const&        layout,
    TimelineScale const& scale,
    bool                 allowInput
) {
    int const total = ctx.state.totalTicks;
    if (total <= 0) return;
    // Unset means "whole replay", so nothing is drawn until the user marks a point.
    int const storedIn  = ctx.commands.exportStartTick();
    int const storedOut = ctx.commands.exportEndTick();
    int const inTick    = mExportMarkerDrag != 0 ? mExportDragInTick : storedIn;
    int const outTick   = mExportMarkerDrag != 0 ? mExportDragOutTick : storedOut;
    if (inTick < 0 || outTick < 0) return;
    if (mExportMarkerDrag == 0 && inTick <= 0 && outTick >= total) return;

    auto*       drawList = ImGui::GetWindowDrawList();
    float const left     = scale.xAt(static_cast<float>(std::clamp(inTick, 0, total)));
    float const right    = scale.xAt(static_cast<float>(std::clamp(outTick, 0, total)));
    float const top      = layout.rulerTop;
    float const bottom   = layout.bodyTop;
    drawList->PushClipRect({layout.canvasLeft, top}, {layout.fullMax.x, bottom}, true);

    // The band lives in the ruler strip, bracketed at each end; the bracket is the grab handle.
    drawList->AddRectFilled({left, top}, {right, bottom}, theme::kExportBand);
    ImVec2 const mouse  = ImGui::GetMousePos();
    bool const   inBand = allowInput && mouse.y >= top && mouse.y <= bottom;
    float const  stem   = std::max(1.0f, 1.5f * metrics::scale());
    float const  jaw    = std::max(4.0f, metrics::gutter() * 0.9f);
    auto const   marker = [&](float x, bool isIn, int dragMode) {
        // Grab area stays wide even though the bracket is thin.
        bool const  hovered = inBand && std::abs(mouse.x - x) <= jaw + 3.0f;
        ImU32 const color = (mExportMarkerDrag == dragMode || hovered) ? theme::kIconHighlight : theme::kExportBracket;
        float const inner = isIn ? x + stem : x - stem;
        float const tip   = isIn ? x + jaw : x - jaw;
        drawList->AddRectFilled({std::min(x, inner), top}, {std::max(x, inner), bottom}, color);
        // Jaws turn the stem into a bracket that faces into the range.
        drawList->AddRectFilled({std::min(inner, tip), top}, {std::max(inner, tip), top + stem}, color);
        drawList->AddRectFilled({std::min(inner, tip), bottom - stem}, {std::max(inner, tip), bottom}, color);
        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            mExportMarkerDrag            = dragMode;
            mExportMarkerDragStartMouseX = mouse.x;
            mExportMarkerDragMoved       = false;
            mExportDragInTick            = inTick;
            mExportDragOutTick           = outTick;
        }
        return hovered;
    };
    bool const overIn  = marker(left, true, 1);
    bool const overOut = marker(right, false, 2);
    if (overIn || overOut || mExportMarkerDrag != 0) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    drawList->PopClipRect();

    if (mExportMarkerDrag == 0) return;
    if (!allowInput || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        int const  mode        = mExportMarkerDrag;
        bool const moved       = mExportMarkerDragMoved;
        int const  finalIn     = mExportDragInTick;
        int const  finalOut    = mExportDragOutTick;
        mExportMarkerDrag      = 0;
        mExportMarkerDragMoved = false;
        mExportDragInTick      = -1;
        mExportDragOutTick     = -1;
        if (allowInput && !moved) {
            seekTo(ctx, mode == 1 ? finalIn : finalOut);
        } else if (moved) {
            if (finalIn <= 0 && finalOut >= total) {
                ctx.commands.clearExportRange();
            } else if (finalIn < finalOut && (finalIn != storedIn || finalOut != storedOut)) {
                ctx.commands.setExportRange(finalIn, finalOut);
            }
        }
        return;
    }
    if (!mExportMarkerDragMoved && std::abs(mouse.x - mExportMarkerDragStartMouseX) >= 3.0f) {
        mExportMarkerDragMoved = true;
    }
    if (!mExportMarkerDragMoved) return;
    // Shift snaps to keyframes, markers and the playhead, matching the modifier used elsewhere on the timeline.
    int dragged = std::clamp(scale.tickAt(mouse.x), 0, total);
    if (ImGui::GetIO().KeyShift) {
        dragged = snapToEditPoints(ctx, dragged, scale.pixelsPerTick, true, false, {}, {});
    }
    if (mExportMarkerDrag == 1) mExportDragInTick = std::min(dragged, std::max(0, mExportDragOutTick - 1));
    else mExportDragOutTick = std::max(dragged, std::min(total, mExportDragInTick + 1));
}

void TimelinePanel::drawRangeBar(PanelContext const& ctx, Layout const& layout, bool allowInput) {
    auto const& state     = ctx.state;
    auto*       drawList  = ImGui::GetWindowDrawList();
    float const barTop    = layout.bodyBottom;
    float const barLeft   = layout.canvasLeft;
    float const barWidth  = layout.canvasWidth;
    float const barHeight = layout.fullMax.y - barTop;
    if (barHeight <= 4.0f) return;

    drawList->AddRectFilled({layout.fullMin.x, barTop}, {layout.fullMax.x, layout.fullMax.y}, theme::kBgHeader);
    drawList->AddLine({layout.fullMin.x, barTop}, {layout.fullMax.x, barTop}, theme::kLine);
    drawList->AddLine(
        {layout.listLeft + layout.listWidth, barTop},
        {layout.listLeft + layout.listWidth, layout.fullMax.y},
        theme::kLine
    );

    float const uiScale = metrics::scale();
    float const centreY = (barTop + 1.0f + layout.fullMax.y) * 0.5f;

    {
        float const   hintFontSize = std::max(10.5f, std::round(metrics::font() * 0.74f));
        ImFont* const font         = ImGui::GetFont();
        float const   stripLeft    = layout.fullMin.x + metrics::gutter();
        float const   stripRight   = layout.listLeft + layout.listWidth - metrics::gutter();
        if (stripRight > stripLeft + 24.0f * uiScale) {
            char zoomLabel[16]{};
            std::snprintf(zoomLabel, sizeof(zoomLabel), "%d%%", static_cast<int>(std::round(mZoomScale * 100.0f)));
            ImVec2 const zoomSize    = font->CalcTextSizeA(hintFontSize, FLT_MAX, 0.0f, zoomLabel);
            float const  zoomX       = std::max(stripLeft, stripRight - zoomSize.x);
            float const  textY       = std::floor(centreY - zoomSize.y * 0.5f + 0.5f);
            bool         zoomHovered = false;
            if (mZoomScale > 1.01f) {
                ImGui::SetCursorScreenPos({zoomX - 3.0f * uiScale, barTop + 1.0f});
                ImGui::InvisibleButton("##timeline-zoom-pct", {zoomSize.x + 6.0f * uiScale, barHeight - 1.0f});
                zoomHovered = allowInput && ImGui::IsItemHovered();
                if (zoomHovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    widgets::hoverTooltip("playback.refactorEditor.timeline.zoomReset"_tr().c_str());
                }
                if (allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                    resetZoom();
                }
            }
            ImU32 const zoomCol =
                zoomHovered ? theme::kIconHighlight : (mZoomScale > 1.01f ? theme::kAccent : theme::kTextDim);
            drawList->AddText(font, hintFontSize, {zoomX, textY}, zoomCol, zoomLabel);

            float const hintAvail = zoomX - metrics::gutter() - stripLeft;
            if (hintAvail > 20.0f * uiScale) {
                std::string const toolHint =
                    mTool == TimelineTool::BoxSelect
                        ? "playback.refactorEditor.timeline.toolHintBoxSelect"_tr()
                        : (mTool == TimelineTool::Razor
                               ? "playback.refactorEditor.timeline.toolHintRazor"_tr()
                               : (mTool == TimelineTool::Pen ? "playback.refactorEditor.timeline.toolHintPen"_tr()
                                                             : "playback.refactorEditor.timeline.toolHintSelect"_tr()));
                std::string const elided = elideTextToWidth(font, hintFontSize, toolHint, hintAvail);
                ImVec4 const      hintClip{stripLeft, barTop, zoomX - metrics::gutter(), layout.fullMax.y};
                drawList->AddText(
                    font,
                    hintFontSize,
                    {stripLeft, textY},
                    theme::kTextDim,
                    elided.c_str(),
                    nullptr,
                    0.0f,
                    &hintClip
                );
            }
        }
    }

    if (barWidth <= 8.0f) return;

    // The thumb is the visible window over the whole replay: its end handles scale, the body pans.
    float const windowSpan  = std::clamp(1.0f / std::max(kMinZoomScale, mZoomScale), 0.02f, 1.0f);
    float const maxScroll   = maxScrollFor(layout.canvasWidth, mZoomScale, state.totalTicks);
    float const windowStart = maxScroll > 0.0f ? (mScrollX / maxScroll) * (1.0f - windowSpan) : 0.0f;
    // Thin bar whose ends carry ring handles centred on the window edges.
    float const radius    = std::max(4.0f, std::min(barHeight, metrics::rangeBar()) * 0.26f);
    float const thumbH    = std::max(3.0f, radius * 1.1f);
    float const top       = centreY - thumbH * 0.5f;
    float const bottom    = centreY + thumbH * 0.5f;
    float const rounding  = thumbH * 0.5f;
    float const ring      = std::max(1.5f, 1.5f * uiScale);
    float const handleW   = radius + 2.0f * uiScale;
    float const minThumb  = handleW * 2.0f + 6.0f * uiScale;
    float const railLeft  = barLeft + radius + ring;
    float const railWidth = barWidth - (radius + ring) * 2.0f;
    if (railWidth <= minThumb) {
        mRangeDragMode = 0;
        return;
    }

    // Deep zoom still draws the thumb wide enough to hold both handles.
    float winLeft  = railLeft + windowStart * railWidth;
    float winRight = winLeft + windowSpan * railWidth;
    if (winRight - winLeft < minThumb) {
        float const centre =
            std::clamp((winLeft + winRight) * 0.5f, railLeft + minThumb * 0.5f, railLeft + railWidth - minThumb * 0.5f);
        winLeft  = centre - minThumb * 0.5f;
        winRight = centre + minThumb * 0.5f;
    }

    ImGui::SetCursorScreenPos({barLeft, barTop + 1.0f});
    ImGui::InvisibleButton("##timeline-range", {barWidth, barHeight - 1.0f});
    ImVec2 const mouse      = ImGui::GetMousePos();
    bool const   barHovered = ImGui::IsItemHovered();
    bool const   nearLeft   = barHovered && std::abs(mouse.x - winLeft) <= handleW;
    bool const   nearRight  = barHovered && !nearLeft && std::abs(mouse.x - winRight) <= handleW;
    bool const   overBody   = barHovered && !nearLeft && !nearRight && mouse.x > winLeft && mouse.x < winRight;
    bool const   idle       = mRangeDragMode == 0;
    float const  leftAmount =
        mAnimator.animate("range-bar", "left", mRangeDragMode == 1 || (idle && nearLeft) ? 1.0f : 0.0f);
    float const rightAmount =
        mAnimator.animate("range-bar", "right", mRangeDragMode == 2 || (idle && nearRight) ? 1.0f : 0.0f);
    // Half way is hover, full is dragging, so each state gets its own colour.
    float const bodyAmount =
        mAnimator.animate("range-bar", "body", mRangeDragMode == 3 ? 1.0f : (idle && overBody ? 0.5f : 0.0f));

    drawList->AddRectFilled({railLeft, top}, {railLeft + railWidth, bottom}, theme::kRangeTrack, rounding);
    ImU32 const thumbColor = bodyAmount <= 0.5f
                               ? lerpColor(theme::kRangeThumb, theme::kRangeThumbHover, bodyAmount * 2.0f)
                               : lerpColor(theme::kRangeThumbHover, theme::kRangeThumbActive, bodyAmount * 2.0f - 1.0f);
    drawList->AddRectFilled({winLeft, top}, {winRight, bottom}, thumbColor, rounding);

    // Hollow rings: the panel colour fills the centre so the bar appears to pass behind them.
    auto const handle = [&](float centreX, float amount) {
        float const r = radius * (1.0f + 0.15f * amount);
        drawList->AddCircleFilled({centreX, centreY}, r, theme::kBgHeader);
        drawList->AddCircle(
            {centreX, centreY},
            r - ring * 0.5f,
            lerpColor(theme::kRangeHandle, theme::kIconHighlight, amount),
            0,
            ring
        );
    };
    handle(winLeft, leftAmount);
    handle(winRight, rightAmount);

    if (!allowInput) {
        mRangeDragMode = 0;
        return;
    }
    if (barHovered || ImGui::IsItemActive()) {
        ImGui::SetMouseCursor(ImGui::IsItemActive() ? theme::kCursorGrabbing : theme::kCursorGrab);
    }
    if (ImGui::IsItemActivated()) {
        if (nearLeft) mRangeDragMode = 1;
        else if (nearRight) mRangeDragMode = 2;
        else if (mouse.x > winLeft && mouse.x < winRight) mRangeDragMode = 3;
        else mRangeDragMode = 4;
        mRangeDragOriginX      = mouse.x;
        mRangeDragOriginScroll = mScrollX;
        mRangeDragOriginZoom   = mZoomScale;
    }
    if (ImGui::IsItemDeactivated()) {
        if (mRangeDragMode == 4) resetZoom();
        mRangeDragMode = 0;
    }
    if (!ImGui::IsItemActive() || mRangeDragMode == 0) return;

    float const spanBefore      = std::clamp(1.0f / std::max(kMinZoomScale, mRangeDragOriginZoom), 0.02f, 1.0f);
    float const maxScrollBefore = maxScrollFor(layout.canvasWidth, mRangeDragOriginZoom, state.totalTicks);
    float const startBefore =
        maxScrollBefore > 0.0f ? (mRangeDragOriginScroll / maxScrollBefore) * (1.0f - spanBefore) : 0.0f;
    float const delta = (mouse.x - mRangeDragOriginX) / railWidth;

    float newStart = startBefore;
    float newSpan  = spanBefore;
    if (mRangeDragMode == 1) {
        newStart = std::clamp(startBefore + delta, 0.0f, startBefore + spanBefore - 0.02f);
        newSpan  = startBefore + spanBefore - newStart;
    } else if (mRangeDragMode == 2) {
        newSpan = std::clamp(spanBefore + delta, 0.02f, 1.0f - startBefore);
    } else if (mRangeDragMode == 3) {
        newStart = std::clamp(startBefore + delta, 0.0f, 1.0f - spanBefore);
    } else {
        return;
    }

    mZoomScale               = std::clamp(1.0f / std::max(0.02f, newSpan), kMinZoomScale, kMaxZoomScale);
    float const clampedSpan  = std::clamp(1.0f / mZoomScale, 0.02f, 1.0f);
    float const maxScrollNow = maxScrollFor(layout.canvasWidth, mZoomScale, state.totalTicks);
    float const startSpan    = std::max(0.0001f, 1.0f - clampedSpan);
    mScrollX                 = std::clamp(newStart / startSpan * maxScrollNow, 0.0f, maxScrollNow);
}

} // namespace playback::editor::ui
