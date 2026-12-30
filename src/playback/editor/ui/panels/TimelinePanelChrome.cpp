#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/core/replay/ReplayTypes.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/editor/ui/components/PlayerPicker.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/TimelineNavigation.h"
#include "playback/ui/component/SearchBar.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <ranges>
#include <utility>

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

std::string
TimelinePanel::markerAt(EditorFrameContext const& ctx, Layout const& layout, TimelineScale const& scale, ImVec2 mouse) const {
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

void TimelinePanel::drawMarkers(EditorFrameContext const& ctx, Layout const& layout, TimelineScale const& scale) {
    auto const project = ctx.state.project;
    if (!project || project->markers.empty()) return;
    auto*       drawList = ImGui::GetWindowDrawList();
    auto const* selected = ctx.selection.getAs<state::editing::model::SelectedMarker>();
    float const half     = kMarkerHalfWidth * metrics::scale();
    float const bottom   = layout.bodyTop - 1.0f;
    // The tag hangs below the tick label row so a marker on a labelled tick leaves the time readable.
    float const  labelFontSize = std::max(10.5f, std::round(metrics::font() * 0.76f));
    float const  labelBottom   = layout.rulerTop + 3.0f * metrics::scale() + labelFontSize;
    float const  top           = std::min(labelBottom, bottom - half * 2.0f);
    ImVec2 const mouse         = ImGui::GetMousePos();
    for (auto const& marker : project->markers) {
        bool const  dragging = mMarkerDragId == marker.id && mMarkerDragMoved;
        int const   tick     = dragging ? mMarkerDragTick : marker.tick;
        float const x        = scale.xAt(static_cast<float>(tick));
        if (x < layout.canvasLeft - half || x > layout.fullMax.x + half) continue;
        bool const  active = dragging || (selected && selected->markerId == marker.id);
        ImU32 const color  = active ? theme::kIconHighlight : theme::kWarning;
        // A tag shape pointing down at its tick, plus a faint line through the lanes.
        drawList
            ->AddLine({x, layout.bodyTop}, {x, layout.bodyBottom}, theme::withAlpha(color, active ? 150 : 70), 1.0f);
        float const shoulder = bottom - half;
        drawList->AddRectFilled({x - half, top}, {x + half, shoulder}, color, 1.5f);
        drawList->AddTriangleFilled({x - half, shoulder}, {x + half, shoulder}, {x, bottom}, color);
        if (std::abs(mouse.x - x) <= half + 2.0f && mouse.y >= layout.rulerTop && mouse.y <= layout.bodyTop
            && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && mMarkerDragId.empty()) {
            ImGui::SetTooltip("%s  %s", marker.label.c_str(), formatTick(marker.tick).c_str());
        }
    }
}

namespace {

// The timeline toolbar uses the design control and icon sizes; other panels still size buttons from the font.
struct ToolbarIcon {
    char const*         glyph  = nullptr;
    widgets::VectorIcon vector = widgets::VectorIcon::Play;
};

constexpr float kToolbarButtonGap     = 2.0f;
constexpr int   kToolbarDisabledAlpha = 0x66;

float toolbarPadX() { return std::round(8.0f * metrics::scale()); }

float toolbarEdgePad(EditorFrameContext const& ctx) {
    return ctx.uiMetrics.isCompact() ? metrics::gutter() : std::round(12.0f * metrics::scale());
}

// A disabled control keeps its tooltip and adds why it is disabled and what to do instead.
std::string tooltipWithReason(std::string tooltip, bool enabled, std::string const& reason) {
    if (enabled || reason.empty()) return tooltip;
    return tooltip + "\n" + reason;
}

float toolbarCaretWidth() { return std::round(metrics::icon() * 0.5f); }

float toolbarChipWidth(char const* label, bool caret) {
    float const caretW = caret ? metrics::iconTextGap() + toolbarCaretWidth() : 0.0f;
    return toolbarPadX() * 2.0f + ImGui::CalcTextSize(label).x + caretW;
}

unsigned int firstCodepoint(char const* text) {
    auto const* s = reinterpret_cast<unsigned char const*>(text);
    if (s[0] < 0x80) return s[0];
    if ((s[0] & 0xe0) == 0xc0) return ((s[0] & 0x1fu) << 6) | (s[1] & 0x3fu);
    if ((s[0] & 0xf0) == 0xe0) return ((s[0] & 0x0fu) << 12) | ((s[1] & 0x3fu) << 6) | (s[2] & 0x3fu);
    return ((s[0] & 0x07u) << 18) | ((s[1] & 0x3fu) << 12) | ((s[2] & 0x3fu) << 6) | (s[3] & 0x3fu);
}

void drawToolbarIcon(ImDrawList* drawList, ToolbarIcon const& icon, ImVec2 const& centre, ImU32 color) {
    float const size = metrics::icon();
    if (!icon.glyph) {
        // Vector marks fill less of their box than the glyphs do; this ratio keeps both at one ink height.
        float const vectorSize = size * metrics::iconButton() / metrics::iconGlyph();
        float const optical    = (icon.vector == widgets::VectorIcon::SnapMagnet) ? 0.84f : 1.0f;
        widgets::drawVectorIcon(drawList, centre, vectorSize * optical, color, icon.vector);
        return;
    }
    ImFont* const      font  = ImGui::GetFont();
    ImFontGlyph const* glyph = nullptr;
    if (ImFontBaked* baked = font->GetFontBaked(size)) {
        glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(firstCodepoint(icon.glyph)));
    }
    ImVec2 position{centre.x - size * 0.5f, centre.y - size * 0.5f};
    if (glyph) {
        position = {
            std::floor(centre.x - (glyph->X0 + glyph->X1) * 0.5f + 0.5f),
            std::floor(centre.y - (glyph->Y0 + glyph->Y1) * 0.5f + 0.5f)
        };
    }
    drawList->AddText(font, size, position, color, icon.glyph);
}

struct ToolbarItem {
    ImVec2 min;
    ImVec2 max;
    bool   clicked;
    bool   hovered;
};

// `boxed` items keep an input-style fill at rest, like a combo; the rest only light up on hover.
ToolbarItem toolbarItem(char const* id, float width, bool enabled, bool active, bool boxed) {
    ToolbarItem item{};
    item.min = ImGui::GetCursorScreenPos();
    item.max = {item.min.x + width, item.min.y + metrics::control()};

    ImGui::BeginDisabled(!enabled);
    item.clicked    = ImGui::InvisibleButton(id, {width, metrics::control()});
    item.hovered    = enabled && ImGui::IsItemHovered();
    bool const held = enabled && ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = IM_COL32(0, 0, 0, 0);
    ImU32 border = IM_COL32(0, 0, 0, 0);
    if (boxed) {
        fill   = held ? theme::kInputBgActive : item.hovered ? theme::kInputBgHover : theme::kInputBg;
        border = (held || item.hovered) ? theme::kButtonBorder : theme::kFineDivider;
    } else if (active) {
        fill   = held ? theme::kAccent : theme::withAlpha(theme::kAccent, item.hovered ? 0x70 : 0x48);
        border = (held || item.hovered) ? theme::kButtonPrimaryBorder : theme::withAlpha(theme::kAccent, 0x98);
    } else if (held || item.hovered) {
        fill   = held ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xb0);
        border = theme::kButtonBorder;
    }

    float const rounding = theme::kButtonRounding * metrics::scale();
    auto*       drawList = ImGui::GetWindowDrawList();
    if ((fill & IM_COL32_A_MASK) != 0) drawList->AddRectFilled(item.min, item.max, fill, rounding);
    if ((border & IM_COL32_A_MASK) != 0) drawList->AddRect(item.min, item.max, border, rounding, 0, 1.0f);
    return item;
}

// Icon-only toolbar button; disabled buttons stay in place at 40%.
bool toolbarButton(char const* id, ToolbarIcon const& icon, char const* tooltip, bool enabled, bool active = false) {
    ToolbarItem const item      = toolbarItem(id, metrics::control(), enabled, active, false);
    bool const        lit       = item.hovered || active;
    ImU32             iconColor = lit ? theme::kIconHighlight : theme::kIconInactive;
    if (!enabled) iconColor = theme::withAlpha(theme::kIconInactive, kToolbarDisabledAlpha);

    auto*       drawList = ImGui::GetWindowDrawList();
    float const centreY  = (item.min.y + item.max.y) * 0.5f;
    drawToolbarIcon(drawList, icon, {(item.min.x + item.max.x) * 0.5f, centreY}, iconColor);
    widgets::itemTooltip(tooltip);
    return item.clicked;
}

// Text chip for readouts such as the speed and zoom; a disabled readout stays legible in the dim text colour.
bool toolbarChip(char const* id, char const* label, float width, char const* tooltip, bool enabled, bool caret) {
    ToolbarItem const item      = toolbarItem(id, width, enabled, false, caret);
    ImU32 const       textColor = !enabled ? theme::kTextDim : item.hovered ? theme::kIconHighlight : theme::kText;
    auto*             drawList  = ImGui::GetWindowDrawList();
    float const       centreY   = (item.min.y + item.max.y) * 0.5f;
    float const       textW     = ImGui::CalcTextSize(label).x;
    float const       caretW    = caret ? metrics::iconTextGap() + toolbarCaretWidth() : 0.0f;
    float const       textX = caret ? item.min.x + toolbarPadX() : std::round((item.min.x + item.max.x - textW) * 0.5f);
    drawList->AddText({textX, widgets::textYForCentre(centreY, label)}, textColor, label);

    if (caret) {
        ImU32 const  caretColor = item.hovered ? theme::kIconHighlight : theme::kIconInactive;
        float const  height     = metrics::control();
        float const  stroke     = std::max(1.5f, height * 0.045f);
        float const  w          = height * 0.11f;
        ImVec2 const c{textX + textW + caretW - toolbarCaretWidth() * 0.5f, centreY};
        drawList->AddLine({c.x - w, c.y - w * 0.5f}, {c.x, c.y + w * 0.5f}, caretColor, stroke);
        drawList->AddLine({c.x, c.y + w * 0.5f}, {c.x + w, c.y - w * 0.5f}, caretColor, stroke);
    }
    widgets::itemTooltip(tooltip);
    return item.clicked;
}

struct TransportCamera {
    state::editing::model::CameraEntity const* checkedCamera{};
    std::string                                label;
};

TransportCamera transportCamera(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;
    if (state.followingRecordedPlayer) {
        auto const subject = playerSubjectLabel(
            state.replayPlayers,
            state.replayEntities,
            state.replaySubjectChoice,
            state.replaySubjectLabel
        );
        return {
            nullptr,
            state.followThirdPerson ? "playback.refactorEditor.viewport.followSubjectThird"_tr(subject)
                                    : "playback.refactorEditor.viewport.followSubject"_tr(subject)
        };
    }
    if (state.project && !state.previewFreeView) {
        auto const& cameras    = state.project->cameras;
        auto        findCamera = [&](auto const& id) -> state::editing::model::CameraEntity const* {
            if (id.empty()) return nullptr;
            auto const it = std::ranges::find(cameras, id, &state::editing::model::CameraEntity::id);
            return it == cameras.end() ? nullptr : &*it;
        };
        // The timeline shot owns the view, but the menu remembers the explicit preview selection.
        auto const* active   = findCamera(state.activeCameraId);
        auto const* selected = findCamera(state.selectedCameraId);
        if (!active && !selected && ctx.ui.autoPreviewEnabled) {
            selected = state::editing::ClipOps::selectedCamera(*state.project, ctx.selection);
        }
        if (active) return {selected ? selected : active, active->name};
        if (selected) return {selected, selected->name};
    }
    return {nullptr, "playback.refactorEditor.viewport.freeCamera"_tr()};
}

void drawCameraSelector(
    EditorFrameContext const& ctx,
    TransportCamera const&    camera,
    bool                      allowInput,
    ImVec2                    size,
    float                     padX,
    float                     gap,
    float                     caretW,
    float                     centreY
) {
    auto const& state     = ctx.state;
    auto const  project   = state.project;
    bool const  following = state.followingRecordedPlayer;
    bool const  enabled =
        allowInput && project && state.editorVisible && !exporting::isExportActive(state.exportStatus.state);
    ImGui::BeginDisabled(!enabled);
    bool const   clicked = ImGui::InvisibleButton("##transport-camera-selector", size);
    ImVec2 const itemMin = ImGui::GetItemRectMin();
    ImVec2 const itemMax = ImGui::GetItemRectMax();
    bool const   hovered = ImGui::IsItemHovered();
    bool const   held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    auto*       dl       = ImGui::GetWindowDrawList();
    float const rounding = theme::kButtonRounding * metrics::scale();
    ImU32 const fill     = held ? theme::kInputBgActive : hovered ? theme::kInputBgHover : theme::kInputBg;
    dl->AddRectFilled(itemMin, itemMax, fill, rounding);
    dl->AddRect(itemMin, itemMax, held || hovered ? theme::kButtonBorder : theme::kFineDivider, rounding);
    ImU32 const color       = enabled ? theme::kText : theme::kTextDim;
    float const iconW       = metrics::iconGlyph();
    float const x           = itemMin.x + padX + iconW + gap;
    float const labelAvailW = size.x - 2.0f * (padX + gap) - iconW - caretW;
    auto const  label       = elideTextToWidth(ImGui::GetFont(), ImGui::GetFontSize(), camera.label, labelAvailW);
    widgets::drawIconAtCentre(dl, ICON_CAMERA, {itemMin.x + padX + iconW * 0.5f, centreY}, color);
    dl->AddText({x, widgets::textYForCentre(centreY, label.c_str())}, color, label.c_str());
    widgets::drawIconAtCentre(
        dl,
        ICON_CHEVRON_DOWN,
        {itemMax.x - padX - caretW * 0.5f, centreY},
        enabled ? theme::kTextSecondary : theme::kTextDim
    );
    widgets::itemTooltip(
        enabled ? "playback.refactorEditor.viewport.cameraTooltip"_tr().c_str()
                : "playback.refactorEditor.viewport.cameraDisabled"_tr().c_str()
    );

    if (clicked && enabled) widgets::openAnchoredPopup("##transport-camera-menu", itemMin, itemMax);
    bool openPlayerPicker = false;
    if (widgets::beginAnchoredPopup("##transport-camera-menu")) {
        if (ImGui::MenuItem(
                "playback.refactorEditor.viewport.freeCamera"_tr().c_str(),
                nullptr,
                !camera.checkedCamera && !following
            )) {
            ctx.selection.clear();
            ctx.submitAction({EditorActionType::ClearPreviewCamera});
        }
        if (project && !project->cameras.empty()) ImGui::Separator();
        if (project) {
            for (auto const& entry : project->cameras) {
                std::string const label = entry.name + "##transport-cam-" + entry.id;
                if (ImGui::MenuItem(label.c_str(), nullptr, camera.checkedCamera == &entry)) {
                    ctx.selection.select(state::editing::model::SelectedCamera{entry.id});
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = entry.id;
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
        auto const shortcut    = input::KeyMap::displayString(input::EditorKeybind::ToggleFollowPerspective);
        auto       perspective = [&](std::string const& label, bool thirdPerson) {
            if (!ImGui::MenuItem(
                    label.c_str(),
                    shortcut.c_str(),
                    following && state.followThirdPerson == thirdPerson,
                    state.replayVisible
                ))
                return;
            if (!following) {
                EditorAction follow{EditorActionType::SetFollowRecordedPlayer};
                follow.value = true;
                follow.id    = state.replaySubjectChoice;
                ctx.submitAction(std::move(follow));
            }
            EditorAction action{EditorActionType::SetFollowThirdPerson};
            action.value = thirdPerson;
            ctx.submitAction(std::move(action));
        };
        perspective("playback.refactorEditor.viewport.firstPerson"_tr(), false);
        perspective("playback.refactorEditor.viewport.thirdPerson"_tr(), true);
        widgets::endAnchoredPopup();
    }
    if (openPlayerPicker) widgets::openAnchoredPopup("##transport-player-picker", itemMin, itemMax);
    PlayerPickerResult pick;
    if (drawPlayerPicker(
            "##transport-player-picker",
            PlayerPickerMode::Follow,
            state.replayPlayers,
            state.replayEntities,
            state.replaySubjectChoice,
            following,
            pick,
            false,
            state.replaySubjectLabel
        )) {
        EditorAction action{EditorActionType::SetFollowRecordedPlayer};
        action.value = !pick.stop;
        if (!pick.stop) action.id = std::move(pick.uuid);
        ctx.submitAction(std::move(action));
    }
}

} // namespace

float TimelinePanel::drawTimecodeReadout(EditorFrameContext const& ctx, float height, int displayTick, bool showTotal) {
    float const       x        = toolbarEdgePad(ctx);
    std::string const curStr   = formatTick(displayTick);
    std::string const totalStr = showTotal ? "  /  " + formatTick(ctx.state.totalTicks) : std::string{};
    float const       curW     = ImGui::CalcTextSize(curStr.c_str()).x;
    float const       totalW   = showTotal ? ImGui::CalcTextSize(totalStr.c_str()).x : 0.0f;
    ImVec2 const      childPos = ImGui::GetWindowPos();
    float const       textY    = widgets::textYForCentre(childPos.y + height * 0.5f, curStr.c_str());
    auto*             drawList = ImGui::GetWindowDrawList();
    drawList->AddText({childPos.x + x, textY}, IM_COL32(0xf6, 0xb8, 0x4c, 0xff), curStr.c_str());
    if (showTotal) drawList->AddText({childPos.x + x + curW, textY}, theme::kTextDim, totalStr.c_str());
    return x + curW + totalW;
}

void TimelinePanel::drawTransportGroup(EditorFrameContext const& ctx, float height, float startX) {
    auto const& state = ctx.state;
    float const unit  = metrics::control();
    float const rowY  = std::max(0.0f, std::round((height - unit) * 0.5f));
    float const gap   = kToolbarButtonGap;
    char        speedLabel[24]{};
    std::snprintf(speedLabel, sizeof(speedLabel), "%.2fx", state.playbackSpeed);

    int const  total          = std::max(0, state.totalTicks);
    int const  currentTick    = std::clamp(mPendingSeekTick >= 0 ? mPendingSeekTick : state.currentTick, 0, total);
    bool const canStepBack    = total > 0 && currentTick > 0;
    bool const canStepForward = total > 0 && currentTick < total;

    std::string const emptyReason = "playback.refactorEditor.timeline.whyNoRecording"_tr();
    std::string const backReason  = total <= 0 ? emptyReason : "playback.refactorEditor.timeline.whyAtStart"_tr();
    std::string const aheadReason = total <= 0 ? emptyReason : "playback.refactorEditor.timeline.whyAtEnd"_tr();

    using widgets::VectorIcon;
    ImGui::SetCursorPos({startX, rowY});
    if (toolbarButton(
            "transport-start",
            {nullptr, VectorIcon::SkipStart},
            tooltipWithReason("playback.refactorEditor.timeline.skipToStart"_tr(), canStepBack, backReason).c_str(),
            canStepBack
        ))
        seekSmartEdge(ctx, false);
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton(
            "transport-prev",
            {nullptr, VectorIcon::StepBack},
            tooltipWithReason("playback.refactorEditor.timeline.previousTick"_tr(), canStepBack, backReason).c_str(),
            canStepBack
        ))
        seekRelative(ctx, -1);
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton(
            "transport-play",
            {nullptr, state.paused ? VectorIcon::Play : VectorIcon::Pause},
            tooltipWithReason(
                state.paused ? "playback.refactorEditor.timeline.play"_tr()
                             : "playback.refactorEditor.timeline.pause"_tr(),
                total > 0,
                emptyReason
            )
                .c_str(),
            total > 0
        )) {
        flushDebouncedSeek(ctx);
        ctx.submitAction({EditorActionType::TogglePause});
    }
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton(
            "transport-next",
            {nullptr, VectorIcon::StepForward},
            tooltipWithReason("playback.refactorEditor.timeline.nextTick"_tr(), canStepForward, aheadReason).c_str(),
            canStepForward
        ))
        seekRelative(ctx, 1);
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton(
            "transport-end",
            {nullptr, VectorIcon::SkipEnd},
            tooltipWithReason("playback.refactorEditor.timeline.skipToEnd"_tr(), canStepForward, aheadReason).c_str(),
            canStepForward
        ))
        seekSmartEdge(ctx, true);

    ImGui::SameLine(0.0f, metrics::gutter());
    if (toolbarChip(
            "transport-speed",
            speedLabel,
            toolbarChipWidth(speedLabel, true),
            "playback.refactorEditor.timeline.speedTooltip"_tr().c_str(),
            true,
            true
        )) {
        widgets::openAnchoredPopup("##transport-speed-menu");
    }
    // The menu lists the speeds themselves; stepping up and down stays on the keyboard shortcuts.
    drawTransportSpeedPopup(ctx);

    bool const        maximized   = ctx.ui.viewportMaximized;
    std::string const fullTooltip = maximized
                                      ? "playback.refactorEditor.viewport.exitFullscreen"_tr()
                                      : "playback.refactorEditor.viewport.fullscreen"_tr(
                                            input::KeyMap::displayString(input::EditorKeybind::ToggleViewportMaximized)
                                        );
    ImGui::SameLine(0.0f, metrics::gutter());
    if (toolbarButton(
            "transport-maximize",
            {nullptr, maximized ? VectorIcon::Restore : VectorIcon::Maximize},
            fullTooltip.c_str(),
            true,
            maximized
        )) {
        ctx.dispatch(state::editor::actions::ToggleViewportMaximized{});
    }
}

void TimelinePanel::drawExportRangeGroup(EditorFrameContext const& ctx, float rowY, float startX) {
    auto const& state     = ctx.state;
    float const gap       = kToolbarButtonGap;
    int const   total     = std::max(0, state.totalTicks);
    int const   exportIn  = ctx.ui.exportUi.startTick.value_or(-1);
    int const   exportOut = ctx.ui.exportUi.endTick.value_or(-1);
    bool const  hasIn     = total > 0 && exportIn > 0 && (exportOut < 0 || exportIn < exportOut);
    bool const  hasOut    = total > 0 && exportOut >= 0 && exportOut < total && (exportIn < 0 || exportOut > exportIn);
    std::string const emptyReason = "playback.refactorEditor.timeline.whyNoRecording"_tr();

    std::string inTooltip = "playback.refactorEditor.timeline.setInPoint"_tr() + " ("
                          + input::KeyMap::displayString(input::EditorKeybind::MarkExportIn) + ")";
    if (hasIn) {
        inTooltip += "\n" + "playback.refactorEditor.timeline.currentInPoint"_tr(widgets::formatTick(exportIn));
    }
    inTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();
    inTooltip  = tooltipWithReason(std::move(inTooltip), total > 0, emptyReason);

    std::string outTooltip = "playback.refactorEditor.timeline.setOutPoint"_tr() + " ("
                           + input::KeyMap::displayString(input::EditorKeybind::MarkExportOut) + ")";
    if (hasOut) {
        outTooltip += "\n" + "playback.refactorEditor.timeline.currentOutPoint"_tr(widgets::formatTick(exportOut));
    }
    outTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();
    outTooltip  = tooltipWithReason(std::move(outTooltip), total > 0, emptyReason);

    using widgets::VectorIcon;
    ImGui::SetCursorPos({startX, rowY});
    if (toolbarButton("transport-mark-in", {nullptr, VectorIcon::MarkIn}, inTooltip.c_str(), total > 0)) {
        if (ImGui::GetIO().KeyShift) {
            seekTo(ctx, state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, false));
        } else {
            ctx.dispatch(state::editor::actions::MarkExportPoint{true, displayTick(ctx)});
        }
    }
    if (total > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right)) widgets::openAnchoredPopup("##transport-io-menu");
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton("transport-mark-out", {nullptr, VectorIcon::MarkOut}, outTooltip.c_str(), total > 0)) {
        if (ImGui::GetIO().KeyShift) {
            seekTo(ctx, state::editing::TimelineNavigation::resolveExportPointTick(total, exportIn, exportOut, true));
        } else {
            ctx.dispatch(state::editor::actions::MarkExportPoint{false, displayTick(ctx)});
        }
    }
    if (total > 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right)) widgets::openAnchoredPopup("##transport-io-menu");

    drawTransportIoPopup(ctx);
}

void TimelinePanel::drawTransportSpeedPopup(EditorFrameContext const& ctx) {
    if (!widgets::beginAnchoredPopup("##transport-speed-menu")) return;
    for (float const speed : core::replay::playbackSpeeds()) {
        char label[16]{};
        std::snprintf(label, sizeof(label), "%gx", static_cast<double>(speed));
        if (ImGui::MenuItem(label, nullptr, std::abs(ctx.state.playbackSpeed - speed) < 0.0001f)) {
            EditorAction action{EditorActionType::SetPlaybackSpeed};
            action.speed = speed;
            ctx.submitAction(std::move(action));
        }
    }
    widgets::endAnchoredPopup();
}

void TimelinePanel::drawTransportIoPopup(EditorFrameContext const& ctx) {
    if (!widgets::beginAnchoredPopup("##transport-io-menu")) return;
    int const  total     = std::max(0, ctx.state.totalTicks);
    int const  exportIn  = ctx.ui.exportUi.startTick.value_or(-1);
    int const  exportOut = ctx.ui.exportUi.endTick.value_or(-1);
    bool const hasIn     = total > 0 && exportIn > 0 && (exportOut < 0 || exportIn < exportOut);
    bool const hasOut    = total > 0 && exportOut >= 0 && exportOut < total && (exportIn < 0 || exportOut > exportIn);
    bool const ranged    = hasIn || hasOut;

    if (ImGui::MenuItem(
            "playback.refactorEditor.timeline.setInPoint"_tr().c_str(),
            input::KeyMap::displayString(input::EditorKeybind::MarkExportIn).c_str(),
            false,
            total > 0
        )) {
        ctx.dispatch(state::editor::actions::MarkExportPoint{true, displayTick(ctx)});
    }
    if (ImGui::MenuItem(
            "playback.refactorEditor.timeline.setOutPoint"_tr().c_str(),
            input::KeyMap::displayString(input::EditorKeybind::MarkExportOut).c_str(),
            false,
            total > 0
        )) {
        ctx.dispatch(state::editor::actions::MarkExportPoint{false, displayTick(ctx)});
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
        ctx.dispatch(state::editor::actions::ClearExportRange{});
    }
    widgets::endAnchoredPopup();
}

void TimelinePanel::drawDesktopTransportBar(EditorFrameContext const& ctx, bool allowInput, float rightReservedWidth) {
    float const  uiScale   = metrics::scale();
    ImVec2 const barMin    = ImGui::GetCursorScreenPos();
    ImVec2 const available = ImGui::GetContentRegionAvail();
    float const  barW      = std::max(1.0f, available.x);
    float const  barH =
        (available.y > 0.0f && available.y < 60.0f * uiScale) ? available.y : std::round(40.0f * uiScale);
    float const reservedRight = std::max(0.0f, rightReservedWidth);
    float const usableRight   = std::max(1.0f, barW - reservedRight);

    auto* parentDrawList = ImGui::GetWindowDrawList();
    parentDrawList->AddRectFilled(barMin, {barMin.x + barW, barMin.y + barH}, theme::kBgPanel);
    parentDrawList->AddLine(barMin, {barMin.x + barW, barMin.y}, theme::kBorder, 1.0f);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##DesktopTransportBar",
        {barW, barH},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    auto*       drawList   = ImGui::GetWindowDrawList();
    auto const& state      = ctx.state;
    int const   totalTicks = std::max(0, state.totalTicks);
    int const   curTick    = std::clamp(displayTick(ctx), 0, totalTicks);
    bool const  hasProject = state.project != nullptr && totalTicks > 0;
    if (!allowInput || !hasProject) {
        mTransportTickEditing = false;
        mTransportRepeatDelta = 0;
    }

    float const itemH    = std::clamp(barH - 12.0f * uiScale, 22.0f * uiScale, 30.0f * uiScale);
    float const itemY    = std::round((barH - itemH) * 0.5f);
    float const unit     = metrics::control();
    float const controlY = std::max(0.0f, std::round((barH - unit) * 0.5f));
    float const centreY  = barMin.y + barH * 0.5f;
    float const rounding = theme::kButtonRounding * uiScale;

    // Pre-measure text labels so narrow widths can tighten spacing smoothly without clipping.
    std::string const tickPrefix  = "playback.refactorEditor.transport.tickPrefix"_tr();
    std::string const tickLabel   = std::to_string(curTick);
    auto const        camera      = transportCamera(ctx);
    float const       cameraTextW = ImGui::CalcTextSize(camera.label.c_str()).x;
    char speedLabel[24]{};
    std::snprintf(speedLabel, sizeof(speedLabel), "%.2fx", state.playbackSpeed);

    float const prefixW     = ImGui::CalcTextSize(tickPrefix.c_str()).x;
    float const tickTextW   = prefixW + ImGui::CalcTextSize(tickLabel.c_str()).x;
    float const speedTextW  = ImGui::CalcTextSize(speedLabel).x;
    float const iconBox     = metrics::iconGlyph();
    float const speedGap    = metrics::iconTextGap();
    float const speedCaretW = toolbarCaretWidth();

    auto lerpRound = [](float a, float b, float t) { return std::round(a + (b - a) * t); };

    float const defaultPadX     = std::round(12.0f * uiScale);
    float const defaultChipGap   = std::round(5.0f * uiScale);
    float const defaultChipPadX = std::round(10.0f * uiScale);
    float const defaultChipW     = std::max(84.0f * uiScale, tickTextW + defaultChipGap + defaultChipPadX * 2.0f);
    float const defaultLeftGap   = std::round(8.0f * uiScale);
    float const defaultCamPad    = toolbarPadX();
    float const defaultLabelW    = std::min(cameraTextW, 160.0f * uiScale);
    float const defaultCamW      = 2.0f * (defaultCamPad + iconBox + speedGap) + defaultLabelW;
    float const defaultLeftW     = defaultChipW + defaultLeftGap + defaultCamW;
    float const defaultStepW     = std::round(30.0f * uiScale);
    float const playW            = unit;
    float const defaultBtnGap    = std::round(6.0f * uiScale);
    float const defaultFullGap   = metrics::gutter();
    float const defaultCenterW   = defaultStepW * 4.0f + playW + defaultBtnGap * 4.0f + defaultFullGap + unit;
    float const defaultSpeedPadX = toolbarPadX();
    float const defaultSpeedW    = toolbarChipWidth(speedLabel, true);
    float const defaultDivGap    = metrics::gutter();
    float const defaultSepW      = defaultDivGap * 2.0f + 1.0f;
    float const defaultIoGap     = kToolbarButtonGap;
    float const defaultRightW    = defaultSpeedW + defaultSepW + unit + defaultIoGap + unit;
    float const defaultTotalW    = defaultPadX * 4.0f + defaultLeftW + defaultCenterW + defaultRightW;

    float const minPadX      = std::round(5.0f * uiScale);
    float const minChipGap   = std::round(4.0f * uiScale);
    float const minChipPadX  = std::round(5.0f * uiScale);
    float const minChipW     = std::max(64.0f * uiScale, tickTextW + minChipGap + minChipPadX * 2.0f);
    float const minLeftGap   = std::round(4.0f * uiScale);
    float const minCamPad    = minLeftGap;
    float const minCamGap    = std::round(2.0f * uiScale);
    float const minLabelW    = std::min(cameraTextW, 64.0f * uiScale);
    float const minCamW      = 2.0f * (minCamPad + minCamGap) + iconBox + speedCaretW + minLabelW;
    float const minLeftW     = minChipW + minLeftGap + minCamW;
    float const minStepW     = std::round(22.0f * uiScale);
    float const minBtnGap    = std::round(2.0f * uiScale);
    float const minFullGap   = std::min(defaultFullGap, minBtnGap);
    float const minCenterW   = minStepW * 4.0f + playW + minBtnGap * 4.0f + minFullGap + unit;
    float const minSpeedPadX = std::min(defaultSpeedPadX, std::round(5.0f * uiScale));
    float const minSpeedW    = minSpeedPadX * 2.0f + speedTextW + speedGap + speedCaretW;
    float const minDivGap    = std::min(defaultDivGap, std::round(3.0f * uiScale));
    float const minSepW      = minDivGap * 2.0f + 1.0f;
    float const minIoGap     = std::min(defaultIoGap, minBtnGap);
    float const minRightW    = minSpeedW + minSepW + unit + minIoGap + unit;
    float const minTotalW    = minPadX * 4.0f + minLeftW + minCenterW + minRightW;

    float const squeeze =
        (usableRight < defaultTotalW)
            ? std::clamp((defaultTotalW - usableRight) / std::max(1.0f, defaultTotalW - minTotalW), 0.0f, 1.0f)
            : 0.0f;

    float const padX       = (squeeze > 0.0f) ? lerpRound(defaultPadX, minPadX, squeeze) : defaultPadX;
    float const sectionGap = padX;
    float const rightEdge  = std::max(padX, usableRight - padX);

    // Left: clickable tick chip with inline InputInt editing.
    float const chipGap  = (squeeze > 0.0f) ? lerpRound(defaultChipGap, minChipGap, squeeze) : defaultChipGap;
    float const chipPadX = (squeeze > 0.0f) ? lerpRound(defaultChipPadX, minChipPadX, squeeze) : defaultChipPadX;
    float const chipW =
        (squeeze > 0.0f)
            ? std::max(lerpRound(84.0f * uiScale, 64.0f * uiScale, squeeze), tickTextW + chipGap + chipPadX * 2.0f)
            : defaultChipW;
    float const leftGroupGap = lerpRound(defaultLeftGap, minLeftGap, squeeze);

    ImGui::SetCursorPos({padX, itemY});
    if (!mTransportTickEditing) {
        ImVec2 const chipMin = ImGui::GetCursorScreenPos();
        ImVec2 const chipMax{chipMin.x + chipW, chipMin.y + itemH};
        ImGui::BeginDisabled(!allowInput || !hasProject);
        bool const clicked = ImGui::InvisibleButton("##transport-tick-chip", {chipW, itemH});
        bool const hovered = allowInput && hasProject && ImGui::IsItemHovered();
        bool const held    = allowInput && hasProject && ImGui::IsItemActive();
        ImGui::EndDisabled();

        ImU32 const fill   = held ? theme::kInputBgActive : hovered ? theme::kInputBgHover : theme::kInputBg;
        ImU32 const border = (held || hovered) ? theme::kButtonBorder : theme::kFineDivider;
        drawList->AddRectFilled(chipMin, chipMax, fill, rounding);
        drawList->AddRect(chipMin, chipMax, border, rounding, 0, 1.0f);
        float const textX = chipMin.x + std::round((chipW - tickTextW - chipGap) * 0.5f);
        drawList->AddText(
            {textX, widgets::textYForCentre(centreY, tickPrefix.c_str())},
            !hasProject ? theme::kTextDim : theme::kTextSecondary,
            tickPrefix.c_str()
        );
        ImU32 const textCol = !hasProject ? theme::kTextDim : hovered ? theme::kIconHighlight : theme::kText;
        drawList->AddText(
            {textX + prefixW + chipGap, widgets::textYForCentre(centreY, tickLabel.c_str())},
            textCol,
            tickLabel.c_str()
        );
        if (hovered) widgets::itemTooltip("playback.refactorEditor.transport.jumpToTick"_tr().c_str());
        if (clicked && allowInput && hasProject) {
            if (!state.paused) {
                flushDebouncedSeek(ctx);
                ctx.submitAction({EditorActionType::TogglePause});
            }
            mTransportTickEditing      = true;
            mTransportTickEditValue    = curTick;
            mTransportTickFocusPending = true;
        }
    } else {
        bool const outOfRange = mTransportTickEditValue < 0 || mTransportTickEditValue > totalTicks;
        if (mTransportTickFocusPending) {
            ImGui::SetKeyboardFocusHere();
            mTransportTickFocusPending = false;
        }
        ImGui::SetNextItemWidth(chipW);
        int colorCount = 0;
        int styleCount = 0;
        if (outOfRange) {
            ImGui::PushStyleColor(ImGuiCol_Border, theme::kError);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::withAlpha(theme::kError, 0x30));
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.5f);
            colorCount = 3;
            styleCount = 1;
        }
        bool const submitted = ImGui::InputInt(
            "##transport-tick-input",
            &mTransportTickEditValue,
            0,
            0,
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
        );
        if (styleCount > 0) ImGui::PopStyleVar(styleCount);
        if (colorCount > 0) ImGui::PopStyleColor(colorCount);

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mTransportTickEditing = false;
        } else if (submitted) {
            seekTo(ctx, std::clamp(mTransportTickEditValue, 0, totalTicks));
            mTransportTickEditing = false;
        } else if (ImGui::IsItemDeactivated()) {
            mTransportTickEditing = false;
        }
    }

    // Center: 5 transport buttons (-5, -1, play/pause, +1, +5) + maximize/restore.
    float const stepW     = (squeeze > 0.0f) ? lerpRound(defaultStepW, minStepW, squeeze) : defaultStepW;
    float const btnGap    = (squeeze > 0.0f) ? lerpRound(defaultBtnGap, minBtnGap, squeeze) : defaultBtnGap;
    float const fullGap   = (squeeze > 0.0f) ? lerpRound(defaultFullGap, minFullGap, squeeze) : defaultFullGap;
    float const centerW   = stepW * 4.0f + playW + btnGap * 4.0f + fullGap + unit;
    float const speedPadX = (squeeze > 0.0f) ? lerpRound(defaultSpeedPadX, minSpeedPadX, squeeze) : defaultSpeedPadX;
    float const speedW =
        (speedPadX < defaultSpeedPadX) ? (speedPadX * 2.0f + speedTextW + speedGap + speedCaretW) : defaultSpeedW;
    float const divGap      = (squeeze > 0.0f) ? lerpRound(defaultDivGap, minDivGap, squeeze) : defaultDivGap;
    float const sepW        = divGap * 2.0f + 1.0f;
    float const ioGap       = (squeeze > 0.0f) ? lerpRound(defaultIoGap, minIoGap, squeeze) : defaultIoGap;
    float const rightTotalW = speedW + sepW + unit + ioGap + unit;
    float const idealCenter = std::round((usableRight - centerW) * 0.5f);
    // Absorb pixel rounding in the label, keeping the transport centred whenever the short label fits.
    float const camPad       = lerpRound(defaultCamPad, minCamPad, squeeze);
    float const camGap       = lerpRound(speedGap, minCamGap, squeeze);
    float const camCaretW    = squeeze > 0.0f ? speedCaretW : iconBox;
    float const camFixedW    = 2.0f * (camPad + camGap) + iconBox + camCaretW;
    float const camX         = padX + chipW + leftGroupGap;
    float const lastCenterX  = rightEdge - rightTotalW - sectionGap - centerW;
    float const targetLabelW = squeeze > 0.0f ? minLabelW : std::min(cameraTextW, 56.0f * uiScale);
    float const labelBudget = std::min(lastCenterX, std::max(idealCenter, camX + camFixedW + targetLabelW + sectionGap))
                            - camX - camFixedW - sectionGap;
    float const maxLabelW = lerpRound(defaultLabelW, minLabelW, squeeze);
    float const camChipW  = camFixedW + std::clamp(labelBudget, 0.0f, maxLabelW);
    ImGui::SetCursorPos({camX, itemY});
    drawCameraSelector(ctx, camera, allowInput, {camChipW, itemH}, camPad, camGap, camCaretW, centreY);

    float const leftGroupW  = chipW + leftGroupGap + camChipW;
    float const minCenterX  = padX + leftGroupW + sectionGap;
    float const maxCenterX  = std::max(minCenterX, lastCenterX);
    float const centerStart = std::clamp(idealCenter, minCenterX, maxCenterX);
    bool const  popupOpen   = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);

    auto drawStepButton = [&](char const* id, char const* label, int delta, float xPos) {
        bool const canStep = allowInput && hasProject && (delta < 0 ? curTick > 0 : curTick < totalTicks);
        ImGui::SetCursorPos({xPos, controlY});
        ImVec2 const bMin = ImGui::GetCursorScreenPos();
        ImVec2 const bMax{bMin.x + stepW, bMin.y + unit};

        ImGui::BeginDisabled(!canStep);
        ImGui::InvisibleButton(id, {stepW, unit});
        bool const hovered = canStep && ImGui::IsItemHovered();
        bool const active  = canStep && ImGui::IsItemActive();
        bool const pressed = canStep && ImGui::IsItemActivated();
        ImGui::EndDisabled();

        if (pressed) {
            if (!state.paused) {
                flushDebouncedSeek(ctx);
                ctx.submitAction({EditorActionType::TogglePause});
            }
            seekRelative(ctx, delta);
            auto const now        = std::chrono::steady_clock::now();
            mTransportRepeatDelta = delta;
            mTransportRepeatStart = now;
            mTransportRepeatLast  = now;
        } else if (mTransportRepeatDelta == delta) {
            if (!canStep || popupOpen || !active || !hovered || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                mTransportRepeatDelta = 0;
            } else {
                auto const    now = std::chrono::steady_clock::now();
                int64_t const heldMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - mTransportRepeatStart).count();
                int64_t const intervalMs = (heldMs >= 1500) ? 50 : 100;
                int64_t const sinceLast =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - mTransportRepeatLast).count();
                if (heldMs >= 350 && sinceLast >= intervalMs) {
                    seekRelative(ctx, delta);
                    mTransportRepeatLast = now;
                }
            }
        }

        ImU32 fill   = IM_COL32(0, 0, 0, 0);
        ImU32 border = IM_COL32(0, 0, 0, 0);
        if (active || hovered) {
            fill   = active ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xb0);
            border = theme::kButtonBorder;
        }
        if ((fill & IM_COL32_A_MASK) != 0) drawList->AddRectFilled(bMin, bMax, fill, rounding);
        if ((border & IM_COL32_A_MASK) != 0) drawList->AddRect(bMin, bMax, border, rounding, 0, 1.0f);

        ImU32 const txtCol = !canStep            ? theme::kTextDim
                           : (hovered || active) ? theme::kIconHighlight
                                                 : theme::kIconInactive;
        float const txtW   = ImGui::CalcTextSize(label).x;
        drawList->AddText(
            {std::round(bMin.x + (stepW - txtW) * 0.5f), widgets::textYForCentre((bMin.y + bMax.y) * 0.5f, label)},
            txtCol,
            label
        );
    };

    float cx = centerStart;
    drawStepButton("##desktop-step-back-5", "-5", -5, cx);
    cx += stepW + btnGap;
    drawStepButton("##desktop-step-back-1", "-1", -1, cx);
    cx += stepW + btnGap;

    {
        bool const playEnabled = allowInput && hasProject;
        bool const playActive  = hasProject && !state.paused;
        ImGui::SetCursorPos({cx, controlY});
        ToolbarItem const playItem  = toolbarItem("##desktop-transport-play", playW, playEnabled, playActive, false);
        bool const        lit       = playItem.hovered || playActive;
        ImU32             iconColor = lit ? theme::kIconHighlight : theme::kIconActive;
        if (!playEnabled) iconColor = theme::withAlpha(theme::kIconActive, kToolbarDisabledAlpha);
        drawToolbarIcon(
            drawList,
            {nullptr, state.paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause},
            {(playItem.min.x + playItem.max.x) * 0.5f, (playItem.min.y + playItem.max.y) * 0.5f},
            iconColor
        );
        std::string const playTip = tooltipWithReason(
            state.paused ? "playback.refactorEditor.timeline.play"_tr() : "playback.refactorEditor.timeline.pause"_tr(),
            hasProject,
            "playback.refactorEditor.timeline.whyNoRecording"_tr()
        );
        widgets::itemTooltip(playTip.c_str());
        if (playItem.clicked && playEnabled) {
            flushDebouncedSeek(ctx);
            ctx.submitAction({EditorActionType::TogglePause});
        }
    }
    cx += playW + btnGap;
    drawStepButton("##desktop-step-fwd-1", "+1", 1, cx);
    cx += stepW + btnGap;
    drawStepButton("##desktop-step-fwd-5", "+5", 5, cx);
    cx += stepW + fullGap;

    bool const        maximized   = ctx.ui.viewportMaximized;
    std::string const fullTooltip = maximized
                                      ? "playback.refactorEditor.viewport.exitFullscreen"_tr()
                                      : "playback.refactorEditor.viewport.fullscreen"_tr(
                                            input::KeyMap::displayString(input::EditorKeybind::ToggleViewportMaximized)
                                        );
    ImGui::SetCursorPos({cx, controlY});
    if (toolbarButton(
            "desktop-transport-maximize",
            {nullptr, maximized ? widgets::VectorIcon::Restore : widgets::VectorIcon::Maximize},
            fullTooltip.c_str(),
            allowInput,
            maximized
        )) {
        ctx.dispatch(state::editor::actions::ToggleViewportMaximized{});
    }

    // Right: speed chip | mark-in & mark-out.
    float const rightStartX = std::max(cx + unit + sectionGap, rightEdge - rightTotalW);

    float rx = rightStartX;
    ImGui::SetCursorPos({rx, controlY});
    if (speedPadX < defaultSpeedPadX) {
        ImVec2 const sMin = ImGui::GetCursorScreenPos();
        ImVec2 const sMax{sMin.x + speedW, sMin.y + metrics::control()};
        ImGui::BeginDisabled(!allowInput);
        bool const clicked = ImGui::InvisibleButton("desktop-transport-speed", {speedW, metrics::control()});
        bool const hovered = allowInput && ImGui::IsItemHovered();
        bool const held    = allowInput && ImGui::IsItemActive();
        ImGui::EndDisabled();
        ImU32 const fill   = held ? theme::kInputBgActive : hovered ? theme::kInputBgHover : theme::kInputBg;
        ImU32 const border = (held || hovered) ? theme::kButtonBorder : theme::kFineDivider;
        drawList->AddRectFilled(sMin, sMax, fill, rounding);
        drawList->AddRect(sMin, sMax, border, rounding, 0, 1.0f);
        float const sCentreY = (sMin.y + sMax.y) * 0.5f;
        float const textX    = sMin.x + speedPadX;
        ImU32 const textCol  = !allowInput ? theme::kTextDim : hovered ? theme::kIconHighlight : theme::kText;
        drawList->AddText({textX, widgets::textYForCentre(sCentreY, speedLabel)}, textCol, speedLabel);
        ImU32 const  caretCol = hovered ? theme::kIconHighlight : theme::kIconInactive;
        float const  height   = metrics::control();
        float const  stroke   = std::max(1.5f, height * 0.045f);
        float const  w        = height * 0.11f;
        ImVec2 const c{textX + speedTextW + speedGap + speedCaretW * 0.5f, sCentreY};
        drawList->AddLine({c.x - w, c.y - w * 0.5f}, {c.x, c.y + w * 0.5f}, caretCol, stroke);
        drawList->AddLine({c.x, c.y + w * 0.5f}, {c.x + w, c.y - w * 0.5f}, caretCol, stroke);
        widgets::itemTooltip("playback.refactorEditor.timeline.speedTooltip"_tr().c_str());
        if (clicked) widgets::openAnchoredPopup("##transport-speed-menu");
    } else if (toolbarChip(
                   "desktop-transport-speed",
                   speedLabel,
                   speedW,
                   "playback.refactorEditor.timeline.speedTooltip"_tr().c_str(),
                   allowInput,
                   true
               )) {
        widgets::openAnchoredPopup("##transport-speed-menu");
    }
    drawTransportSpeedPopup(ctx);
    rx += speedW;

    widgets::toolbarDivider(drawList, barMin.x + std::round(rx + divGap), barMin.y, barH);
    rx += sepW;

    int const  exportIn  = ctx.ui.exportUi.startTick.value_or(-1);
    int const  exportOut = ctx.ui.exportUi.endTick.value_or(-1);
    bool const hasIn     = hasProject && exportIn > 0 && (exportOut < 0 || exportIn < exportOut);
    bool const hasOut =
        hasProject && exportOut >= 0 && exportOut < totalTicks && (exportIn < 0 || exportOut > exportIn);
    std::string const emptyReason = "playback.refactorEditor.timeline.whyNoRecording"_tr();

    std::string inTooltip = "playback.refactorEditor.timeline.setInPoint"_tr() + " ("
                          + input::KeyMap::displayString(input::EditorKeybind::MarkExportIn) + ")";
    if (hasIn) {
        inTooltip += "\n" + "playback.refactorEditor.timeline.currentInPoint"_tr(widgets::formatTick(exportIn));
    }
    inTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();
    inTooltip  = tooltipWithReason(std::move(inTooltip), hasProject, emptyReason);

    std::string outTooltip = "playback.refactorEditor.timeline.setOutPoint"_tr() + " ("
                           + input::KeyMap::displayString(input::EditorKeybind::MarkExportOut) + ")";
    if (hasOut) {
        outTooltip += "\n" + "playback.refactorEditor.timeline.currentOutPoint"_tr(widgets::formatTick(exportOut));
    }
    outTooltip += "\n" + "playback.refactorEditor.timeline.ioButtonHint"_tr();
    outTooltip  = tooltipWithReason(std::move(outTooltip), hasProject, emptyReason);

    using widgets::VectorIcon;
    ImGui::SetCursorPos({rx, controlY});
    if (toolbarButton(
            "desktop-transport-mark-in",
            {nullptr, VectorIcon::MarkIn},
            inTooltip.c_str(),
            allowInput && hasProject
        )) {
        if (ImGui::GetIO().KeyShift) {
            seekTo(
                ctx,
                state::editing::TimelineNavigation::resolveExportPointTick(totalTicks, exportIn, exportOut, false)
            );
        } else {
            ctx.dispatch(state::editor::actions::MarkExportPoint{true, curTick});
        }
    }
    if (allowInput && hasProject && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        widgets::openAnchoredPopup("##transport-io-menu");
    }
    rx += unit + ioGap;

    ImGui::SetCursorPos({rx, controlY});
    if (toolbarButton(
            "desktop-transport-mark-out",
            {nullptr, VectorIcon::MarkOut},
            outTooltip.c_str(),
            allowInput && hasProject
        )) {
        if (ImGui::GetIO().KeyShift) {
            seekTo(
                ctx,
                state::editing::TimelineNavigation::resolveExportPointTick(totalTicks, exportIn, exportOut, true)
            );
        } else {
            ctx.dispatch(state::editor::actions::MarkExportPoint{false, curTick});
        }
    }
    if (allowInput && hasProject && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        widgets::openAnchoredPopup("##transport-io-menu");
    }
    drawTransportIoPopup(ctx);

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

timeline_toolbar::GroupWidths TimelinePanel::toolbarWidths(EditorFrameContext const& ctx) const {
    float const unit = metrics::control();
    float const gap  = kToolbarButtonGap;
    if (ctx.uiMetrics.isCompact()) {
        timeline_toolbar::GroupWidths w;
        w.inOut     = unit * 2.0f + gap;
        w.history   = unit * 2.0f + gap;
        w.snap      = unit;
        w.separator = metrics::gutter() * 2.0f + 1.0f;
        w.edge      = toolbarEdgePad(ctx);
        return w;
    }
    char speedLabel[24]{};
    std::snprintf(speedLabel, sizeof(speedLabel), "%.2fx", ctx.state.playbackSpeed);
    // The total is the widest time the readout shows, so the layout does not shift as the playhead moves.
    std::string const totalTime = formatTick(ctx.state.totalTicks);

    timeline_toolbar::GroupWidths w;
    bool const  medium  = ctx.uiMetrics.layoutClass == core::ui::LayoutClass::Medium && !ctx.uiMetrics.isTouch();
    float const edgePad = toolbarEdgePad(ctx);
    w.timecode          = edgePad + ImGui::CalcTextSize(totalTime.c_str()).x;
    w.total             = ImGui::CalcTextSize(("  /  " + totalTime).c_str()).x;
    w.play =
        unit * 5.0f + gap * 4.0f + metrics::gutter() + toolbarChipWidth(speedLabel, true) + metrics::gutter() + unit;
    w.inOut     = unit * 2.0f + gap;
    w.history   = unit * 2.0f + gap;
    w.snap      = unit;
    w.separator = medium ? (std::round(metrics::gutter() * 1.25f) + 1.0f) : (metrics::gutter() * 2.0f + 1.0f);
    w.edge      = edgePad;
    return w;
}

float TimelinePanel::toolbarHeight(EditorFrameContext const& ctx, float width) const {
    if (ctx.uiMetrics.isCompact()) {
        if (ctx.uiMetrics.isTouch()) {
            float const uiScale     = metrics::scale();
            float const touchMinHit = std::clamp(ctx.uiMetrics.minHitSizePx, 36.0f * uiScale, 44.0f * uiScale);
            return std::max(metrics::controlRow(), std::round(touchMinHit) + 2.0f * uiScale);
        }
        return metrics::controlRow();
    }
    float const uiScale = metrics::scale();
    bool const  medium  = ctx.uiMetrics.layoutClass == core::ui::LayoutClass::Medium && !ctx.uiMetrics.isTouch();
    float const rowH =
        medium ? (metrics::control() + std::round(6.0f * uiScale)) : (metrics::control() + std::round(8.0f * uiScale));
    return rowH * static_cast<float>(timeline_toolbar::fit(width, toolbarWidths(ctx)).rows);
}

void TimelinePanel::drawTitleRow(EditorFrameContext const& ctx, Layout const& layout, int displayTick) {
    float const height = layout.titleBottom - layout.fullMin.y;
    if (height <= 0.5f) return;
    float const width    = layout.fullMax.x - layout.fullMin.x;
    auto*       drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(layout.fullMin, {layout.fullMax.x, layout.titleBottom}, theme::kBgHeader);
    drawList->AddLine({layout.fullMin.x, layout.titleBottom}, {layout.fullMax.x, layout.titleBottom}, theme::kBorder);

    ImGui::SetCursorScreenPos(layout.fullMin);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild("##TimelineTitle", {width, height}, false, ImGuiWindowFlags_NoScrollbar);
    bool const  exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
    float const rowH =
        ctx.uiMetrics.isCompact() ? height : (height / static_cast<float>(std::max(1, layout.toolbarFit.rows)));
    float const unit   = metrics::control();
    float const rowY   = std::max(0.0f, std::round((rowH - unit) * 0.5f));
    float const gap    = kToolbarButtonGap;
    float const divGap = metrics::gutter();

    auto*      childDrawList = ImGui::GetWindowDrawList();
    auto const separator     = [&](float x, float rowTop) {
        widgets::toolbarDivider(childDrawList, layout.fullMin.x + std::round(x), layout.fullMin.y + rowTop, rowH);
    };

    if (ctx.uiMetrics.isCompact()) {
        // CompactTouchShell owns the persistent bottom transport bar and timecode readout; keep this row dedicated
        // to single-row editing actions so tracks keep maximum vertical space on small screens.
        bool const        hasProject      = ctx.state.project != nullptr;
        std::string const exportingReason = "playback.refactorEditor.timeline.whyExporting"_tr();
        std::string const addKeyBlocked   = ctx.ui.timelineCapabilities.addCameraKeyframeBlockedReason;
        bool const        canAddKey       = hasProject && !exportActive && addKeyBlocked.empty();
        bool const        canSplit        = hasProject && !exportActive && ctx.ui.timelineCapabilities.canSplitClipAtPlayhead;
        bool const        canAddMarker    = hasProject && !exportActive;
        bool const        canDelete       = hasProject && !exportActive && ctx.selection.hasSelection();
        float const compactGap = std::max(gap, std::round((ctx.uiMetrics.isTouch() ? 6.0f : 4.0f) * metrics::scale()));
        float const sepW       = divGap * 2.0f + 1.0f;

        std::string const addKeyTooltip = tooltipWithReason(
            "playback.refactorEditor.viewport.menuAddKeyframeHere"_tr(),
            canAddKey,
            exportActive ? exportingReason : addKeyBlocked
        );
        std::string const splitTooltip  = "playback.refactorEditor.timeline.splitClip"_tr();
        std::string const markerTooltip = "playback.refactorEditor.timeline.addMarkerHere"_tr();

        float cursorX = divGap;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton("timeline-compact-add-key", {ICON_ADD_KEYFRAME}, addKeyTooltip.c_str(), canAddKey)) {
            ctx.dispatch(state::editor::actions::AddCameraKeyframeAtPlayhead{});
        }
        cursorX += unit + compactGap;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton("timeline-compact-split", {ICON_SPLIT}, splitTooltip.c_str(), canSplit)) {
            ctx.dispatch(state::editor::actions::SplitClipAtPlayhead{});
        }
        cursorX += unit + compactGap;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton("timeline-compact-marker", {ICON_ADD_MARKER}, markerTooltip.c_str(), canAddMarker)) {
            ctx.dispatch(state::editor::actions::AddMarkerAtPlayhead{});
        }
        cursorX += unit + compactGap;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton("timeline-compact-delete", {ICON_DELETE}, "", canDelete)) {
            ctx.dispatch(state::editor::actions::DeleteSelection{});
        }
        cursorX += unit;

        separator(cursorX + divGap, 0.0f);
        cursorX += sepW;
        drawExportRangeGroup(ctx, rowY, cursorX);
        cursorX += unit * 2.0f + gap;

        separator(cursorX + divGap, 0.0f);
        cursorX += sepW;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton(
                "timeline-snap",
                {nullptr, widgets::VectorIcon::SnapMagnet},
                "playback.refactorEditor.timeline.snapTooltip"_tr().c_str(),
                true,
                mSnapEnabled
            )) {
            mSnapEnabled = !mSnapEnabled;
            ctx.dispatch(state::editor::actions::SetSnapEnabled{mSnapEnabled});
        }
        cursorX += unit + compactGap;
        ImGui::SetCursorPos({cursorX, rowY});
        if (toolbarButton("timeline-compact-zoom-fit", {ICON_RESET}, "", true)) {
            mZoomScale = kMinZoomScale;
            mScrollX   = 0.0f;
        }

        ImGui::EndChild();
        ImGui::PopStyleVar();
        return;
    }

    auto const  fit       = layout.toolbarFit;
    bool const  wrapped   = fit.rows > 1;
    auto const  w         = toolbarWidths(ctx);
    float const timeRight = drawTimecodeReadout(ctx, rowH, displayTick, fit.showTotal);
    float const playX     = std::round(fit.playX);
    drawTransportGroup(ctx, rowH, playX);
    if (fit.leftDivider) separator((timeRight + playX) * 0.5f, 0.0f);

    float const rightX    = std::round(fit.rightX);
    float const rightRowY = wrapped ? rowH : 0.0f;
    if (fit.rightDivider) separator((playX + w.play + rightX) * 0.5f, 0.0f);
    drawExportRangeGroup(ctx, rightRowY + rowY, rightX);

    std::string const exportingReason = "playback.refactorEditor.timeline.whyExporting"_tr();
    bool const        canUndo         = ctx.state.canUndo && !exportActive;
    bool const        canRedo         = ctx.state.canRedo && !exportActive;
    std::string const undoTooltip     = tooltipWithReason(
        ((ctx.state.canUndo && !ctx.state.undoLabel.empty())
                 ? "playback.refactorEditor.menu.undoAction"_tr(translateHistoryLabel(ctx.state.undoLabel))
                 : "playback.refactorEditor.menu.undo"_tr())
            + " (" + input::KeyMap::displayString(input::EditorKeybind::Undo) + ")",
        canUndo,
        exportActive ? exportingReason : "playback.refactorEditor.timeline.whyNothingToUndo"_tr()
    );
    std::string const redoTooltip = tooltipWithReason(
        ((ctx.state.canRedo && !ctx.state.redoLabel.empty())
             ? "playback.refactorEditor.menu.redoAction"_tr(translateHistoryLabel(ctx.state.redoLabel))
             : "playback.refactorEditor.menu.redo"_tr())
            + " (" + input::KeyMap::displayString(input::EditorKeybind::Redo) + ")",
        canRedo,
        exportActive ? exportingReason : "playback.refactorEditor.timeline.whyNothingToRedo"_tr()
    );

    float const sepHalf  = (w.separator - 1.0f) * 0.5f;
    float const historyX = rightX + w.inOut + w.separator;
    separator(rightX + w.inOut + sepHalf, rightRowY);
    ImGui::SetCursorPos({historyX, rightRowY + rowY});
    if (toolbarButton("timeline-undo", {ICON_UNDO}, undoTooltip.c_str(), canUndo)) {
        ctx.dispatch(state::editor::actions::Undo{});
    }
    ImGui::SameLine(0.0f, gap);
    if (toolbarButton("timeline-redo", {ICON_REDO}, redoTooltip.c_str(), canRedo)) {
        ctx.dispatch(state::editor::actions::Redo{});
    }

    float const snapX = historyX + w.history + w.separator;
    separator(historyX + w.history + sepHalf, rightRowY);
    ImGui::SetCursorPos({snapX, rightRowY + rowY});
    if (toolbarButton(
            "timeline-snap",
            {nullptr, widgets::VectorIcon::SnapMagnet},
            "playback.refactorEditor.timeline.snapTooltip"_tr().c_str(),
            true,
            mSnapEnabled
        )) {
        mSnapEnabled = !mSnapEnabled;
        ctx.dispatch(state::editor::actions::SetSnapEnabled{mSnapEnabled});
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void TimelinePanel::drawSceneTabs(EditorFrameContext const& ctx, Layout const& layout, bool allowInput) {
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
    bool const  touch      = ctx.uiMetrics.isTouch();
    float const padX       = touch ? 16.0f * uiScale : 14.0f * uiScale;
    float const closeW     = touch ? std::round(24.0f * uiScale) : 12.0f * uiScale;
    float const closeGap   = touch ? 8.0f * uiScale : 6.0f * uiScale;
    float const minTabW    = touch ? 104.0f * uiScale : 78.0f * uiScale;
    bool const  canClose   = project->scenes.size() > 1;
    float       totalTabsW = 0.0f;
    for (auto const& scene : project->scenes) {
        ImVec2 const textSize  = ImGui::CalcTextSize(scene.name.c_str());
        totalTabsW            += std::max(minTabW, textSize.x + padX * 2.0f + (canClose ? (closeGap + closeW) : 0.0f));
    }

    float const addSize     = std::max(18.0f * uiScale, height - 6.0f * uiScale);
    float const addPad      = metrics::gutter() * 0.5f;
    float const rightBtnGap = 4.0f * uiScale;
    float const rightReserve =
        layout.hideTopToolbar ? (addSize * 2.0f + rightBtnGap + metrics::gutter() * 0.75f) : 0.0f;
    float const maxTabsW = std::max(40.0f, width - addSize - addPad * 2.0f - metrics::gutter() * 0.75f - rightReserve);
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
        float const  tabW     = std::max(minTabW, textSize.x + padX * 2.0f + (canClose ? (closeGap + closeW) : 0.0f));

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
    float const rightEdge    = layout.fullMax.x - metrics::gutter() * 0.75f;
    float       summaryRight = rightEdge;
    if (layout.hideTopToolbar) {
        float const fitX  = rightEdge - addSize;
        float const snapX = fitX - rightBtnGap - addSize;
        float const btnY  = top + (height - addSize) * 0.5f;
        summaryRight      = snapX - metrics::gutter() * 0.75f;

        // Snap toggle button.
        ImGui::SetCursorScreenPos({snapX, btnY});
        bool const snapClicked = ImGui::InvisibleButton("timeline-scene-snap", {addSize, addSize}) && allowInput;
        bool const snapHovered = allowInput && ImGui::IsItemHovered();
        bool const snapHeld    = allowInput && ImGui::IsItemActive();
        if (snapClicked) {
            mSnapEnabled = !mSnapEnabled;
            ctx.dispatch(state::editor::actions::SetSnapEnabled{mSnapEnabled});
        }
        if (mSnapEnabled || snapHovered || snapHeld) {
            ImU32 const bg =
                mSnapEnabled ? (snapHeld ? theme::kAccent : theme::withAlpha(theme::kAccent, snapHovered ? 0x70 : 0x48))
                             : (snapHeld ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xa0));
            drawList->AddRectFilled({snapX, btnY}, {snapX + addSize, btnY + addSize}, bg, 3.0f * uiScale);
        }
        widgets::drawVectorIcon(
            drawList,
            {snapX + addSize * 0.5f, btnY + addSize * 0.5f},
            addSize * 0.68f,
            (mSnapEnabled || snapHovered) ? theme::kIconHighlight : theme::kIconInactive,
            widgets::VectorIcon::SnapMagnet
        );
        widgets::itemTooltip("playback.refactorEditor.timeline.snapTooltip"_tr().c_str());

        // Zoom fit/reset button.
        ImGui::SetCursorScreenPos({fitX, btnY});
        bool const fitClicked = ImGui::InvisibleButton("timeline-scene-zoom-fit", {addSize, addSize}) && allowInput;
        bool const fitHovered = allowInput && ImGui::IsItemHovered();
        bool const fitHeld    = allowInput && ImGui::IsItemActive();
        if (fitClicked) {
            resetZoom();
        }
        if (fitHovered || fitHeld) {
            drawList->AddRectFilled(
                {fitX, btnY},
                {fitX + addSize, btnY + addSize},
                fitHeld ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xa0),
                3.0f * uiScale
            );
        }
        drawCompactIconAtCentre(
            drawList,
            ICON_RESET,
            {fitX + addSize * 0.5f, btnY + addSize * 0.5f},
            std::round(metrics::font() * 0.86f),
            fitHovered ? theme::kIconHighlight : theme::kIconInactive
        );
        widgets::itemTooltip("playback.refactorEditor.timeline.zoomReset"_tr().c_str());
    }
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
}

void TimelinePanel::drawToolStrip(EditorFrameContext const& ctx, Layout const& layout, bool allowInput) {
    bool const  touch    = ctx.uiMetrics.isTouch();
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

    float const stripTopY  = layout.rulerTop;
    float const stripH     = std::max(1.0f, layout.bodyBottom - stripTopY);
    float const edgePad    = std::round(6.0f * scale);
    float const gapY       = std::round(4.0f * scale);
    float const availH     = std::max(40.0f, stripH - edgePad * 2.0f);
    float const maxBtnForH = std::max(16.0f, std::floor((availH - gapY * 3.0f) / 4.0f));
    float const btnSize =
        touch ? std::clamp(
                    maxBtnForH,
                    std::round(26.0f * scale),
                    std::max(std::round(26.0f * scale), std::min(std::round(36.0f * scale), stripW - 4.0f * scale))
                )
              : std::min({
                    metrics::iconButton(),
                    std::max(14.0f * scale, stripW - 6.0f * scale),
                    maxBtnForH,
                });
    float const stepY       = btnSize + gapY;
    float const totalStackH = btnSize * 4.0f + gapY * 3.0f;
    bool const  scrollStrip = touch && (totalStackH + edgePad * 2.0f > stripH);

    ImGui::SetCursorScreenPos({layout.fullMin.x, stripTopY});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##TimelineToolStrip",
        {stripW, stripH},
        false,
        scrollStrip ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoScrollbar
    );
    auto*       stripDrawList = ImGui::GetWindowDrawList();
    float const padX          = std::max(0.0f, std::round((stripW - btnSize) * 0.5f));
    float const padTop        = edgePad;

    auto const toolStripButton =
        [&](char const* id, ImVec2 const& pos, bool active, char const* tooltip, auto&& drawGlyph) {
            ImGui::SetCursorPos(pos);
            ImVec2 const origin  = ImGui::GetCursorScreenPos();
            bool const   clicked = ImGui::InvisibleButton(id, {btnSize, btnSize});
            bool const   hovered = allowInput && ImGui::IsItemHovered();
            bool const   held    = allowInput && ImGui::IsItemActive();
            ImU32 const  iconCol =
                widgets::drawRailButtonChrome(stripDrawList, origin, btnSize, active, hovered, held, true);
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
            mTool == state::editor::TimelineTool::Select,
            selectTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::SelectCursor);
            }
        )) {
        mTool = state::editor::TimelineTool::Select;
        ctx.dispatch(state::editor::actions::SetTimelineTool{mTool});
    }
    if (toolStripButton(
            "timeline-tool-box-select",
            {padX, padTop + stepY},
            mTool == state::editor::TimelineTool::BoxSelect,
            boxSelectTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::BoxSelect);
            }
        )) {
        mTool = state::editor::TimelineTool::BoxSelect;
        ctx.dispatch(state::editor::actions::SetTimelineTool{mTool});
    }
    if (toolStripButton(
            "timeline-tool-razor",
            {padX, padTop + stepY * 2.0f},
            mTool == state::editor::TimelineTool::Razor,
            razorTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                float const iconSz = std::min(std::round(metrics::font() * 1.05f), std::round(btnSize * 0.80f));
                drawCompactIconAtCentre(stripDrawList, ICON_SPLIT, centre, iconSz, col);
            }
        )) {
        mTool = state::editor::TimelineTool::Razor;
        ctx.dispatch(state::editor::actions::SetTimelineTool{mTool});
    }
    if (toolStripButton(
            "timeline-tool-pen",
            {padX, padTop + stepY * 3.0f},
            mTool == state::editor::TimelineTool::Pen,
            penTip.c_str(),
            [&](ImVec2 const& centre, ImU32 col) {
                widgets::drawVectorIcon(stripDrawList, centre, btnSize * 0.92f, col, widgets::VectorIcon::PenTool);
            }
        )) {
        mTool = state::editor::TimelineTool::Pen;
        ctx.dispatch(state::editor::actions::SetTimelineTool{mTool});
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void TimelinePanel::drawTrackHeaders(EditorFrameContext const& ctx, Layout const& layout, bool allowInput) {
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
    bool const  touch            = ctx.uiMetrics.isTouch();
    float const btnSize          = touch
                                     ? std::min(std::max(24.0f, layout.headerHeight - 4.0f * scale), std::round(30.0f * scale))
                                     : std::min(layout.headerHeight - 6.0f * scale, std::round(20.0f * scale));
    float const btnY             = std::max(0.0f, (layout.headerHeight - btnSize) * 0.5f);
    float const padX             = metrics::gutter() * 0.5f;
    float const gap              = metrics::gutter() * 0.5f;
    bool        openAddTrackMenu = false;
    ImVec2      addMenuMin{};
    ImVec2      addMenuMax{};
    if (layout.compactSheetMode) {
        // The outer compact sheet header already provides track creation.
    } else {
        float const fontSize = ImGui::GetFontSize();
        float const searchPadY =
            touch ? std::max(4.0f * scale, std::floor((layout.headerHeight - fontSize - 6.0f * scale) * 0.5f))
                  : 2.0f * scale;
        float const maxPillH = std::max(fontSize, layout.headerHeight - 6.0f * scale);
        float const pillH    = std::min(maxPillH, fontSize + searchPadY * 2.0f);
        float const pillY    = std::max(0.0f, std::floor((layout.headerHeight - pillH) * 0.5f));
        float const pillW    = std::max(32.0f, listW - padX * 2.0f - btnSize - gap);

        ImGui::SetCursorPos({padX, pillY});
        playback::ui::searchBar(
            "##timeline-search",
            mTrackSearch,
            {
                .hint     = "playback.refactorEditor.timeline.searchTracks"_tr(),
                .widthPx  = pillW,
                .heightPx = pillH,
                .enabled  = allowInput,
            }
        );

        ImGui::SetCursorPos({padX + pillW + gap, btnY});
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
                    held ? theme::kButtonSubtleActive : theme::kButtonSubtleHover,
                    6.0f * scale
                );
            }
            drawCompactIconAtCentre(
                ctrlDrawList,
                ICON_ADD,
                {addOrigin.x + btnSize * 0.5f, addOrigin.y + btnSize * 0.5f},
                std::round(metrics::font() * 0.92f),
                (hovered || held) ? theme::kIconHighlight : theme::kIconInactive
            );
            widgets::itemTooltip("playback.refactorEditor.timeline.addTrack"_tr().c_str());
        }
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

    auto const* selectedCameraRow =
        project ? state::editing::ClipOps::selectedCamera(*project, ctx.selection) : nullptr;
    auto const selectedAudioTrackId = ctx.selection.selectedAudioTrackId();
    auto const selectedAudioClip    = ctx.selection.selectedAudioClip();
    bool       openTrackMenu        = false;
    ImVec2     trackMenuMin{};
    ImVec2     trackMenuMax{};
    bool       openSpeedMenu = false;
    ImVec2     speedMenuMin{};
    ImVec2     speedMenuMax{};
    bool       openFreezeMenu = false;
    ImVec2     freezeMenuMin{};
    ImVec2     freezeMenuMax{};
    bool       openTimelapseMenu = false;
    ImVec2     timelapseMenuMin{};
    ImVec2     timelapseMenuMax{};
    bool       openTimeOfDayMenu = false;
    ImVec2     timeOfDayMenuMin{};
    ImVec2     timeOfDayMenuMax{};
    bool       openWeatherMenu = false;
    ImVec2     weatherMenuMin{};
    ImVec2     weatherMenuMax{};
    bool       openAudioMenu = false;
    ImVec2     audioMenuMin{};
    ImVec2     audioMenuMax{};
    float      rowY = layout.camerasTop - mScrollY;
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
                         : (!row.cameraId.empty() && selectedCameraRow && selectedCameraRow->id == row.cameraId);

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
                lerpColor(theme::withAlpha(theme::kRowHighlight, 0), theme::kRowHighlight, highlight)
            );
        }
        drawList->AddLine({listLeft, rowBottom}, {listLeft + listW, rowBottom}, theme::kBorderSubtle);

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
        std::string const& label = row.name;
        // The track icon, label and visibility control share the same fractional row centre.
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
            {labelX + iconBox * 0.5f, rowCentre},
            iconColor
        );
        labelX += iconBox + metrics::gutter() * 0.5f;

        float const controlWidth  = touch ? std::max(std::round(metrics::font() * 1.15f), std::round(28.0f * scale))
                                          : std::round(metrics::font() * 1.15f);
        float const controlGap    = (touch ? 4.0f : 2.0f) * scale;
        float const eyeX          = listLeft + listW - controlWidth - metrics::gutter();
        float const muteX         = isAudioRow ? (eyeX - controlWidth - controlGap) : eyeX;
        float const lockX         = (isAudioRow ? muteX : eyeX) - controlWidth - controlGap;
        float const addX          = lockX - controlWidth - controlGap;
        bool const  showLock      = row.locked || hovered || (touch && selected);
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectSpeedTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                mSpeedLaneMenuTick = -1;
                speedMenuMin       = ImGui::GetItemRectMin();
                speedMenuMax       = ImGui::GetItemRectMax();
                openSpeedMenu      = true;
            }
        } else if (isFreezeRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectFreezeTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectFreezeTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                mFreezeLaneMenuTick = -1;
                freezeMenuMin       = ImGui::GetItemRectMin();
                freezeMenuMax       = ImGui::GetItemRectMax();
                openFreezeMenu      = true;
            }
        } else if (isTimelapseRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectTimelapseTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectTimelapseTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                mTimelapseLaneMenuTick = -1;
                timelapseMenuMin       = ImGui::GetItemRectMin();
                timelapseMenuMax       = ImGui::GetItemRectMax();
                openTimelapseMenu      = true;
            }
        } else if (isTimeOfDayRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                mTimeOfDayLaneMenuTick = -1;
                timeOfDayMenuMin       = ImGui::GetItemRectMin();
                timeOfDayMenuMax       = ImGui::GetItemRectMax();
                openTimeOfDayMenu      = true;
            }
        } else if (isWeatherRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectWeatherTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectWeatherTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                mWeatherLaneMenuTick = -1;
                weatherMenuMin       = ImGui::GetItemRectMin();
                weatherMenuMax       = ImGui::GetItemRectMax();
                openWeatherMenu      = true;
            }
        } else if (isAudioRow) {
            if (clicked && mouse.x < controlsLeft) {
                ctx.selection.selectAudioTrack(row.id);
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.selectAudioTrack(row.id);
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                if (ctx.ui.autoPreviewEnabled) {
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = row.cameraId;
                    ctx.submitAction(std::move(action));
                }
            } else if (rowRightClicked && mouse.x < controlsLeft && mTrackDragCameraId.empty()) {
                ctx.selection.select(state::editing::model::SelectedCamera{row.cameraId});
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    EditorFrameContext const& ctx,
    Layout const&             layout,
    TimelineScale const&      scale,
    int /*displayTick*/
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
        float const       labelY     = layout.rulerTop + 2.0f * uiScale;
        // Skip instead of clamping into place; clamping stacks labels on top of each other at the edges.
        if (labelX >= lastLabelEnd + 6.0f * uiScale && labelX + labelWidth <= layout.fullMax.x - 4.0f * uiScale) {
            drawList->AddText(font, labelFontSize, {labelX, labelY}, theme::kTextDim, label.c_str());
            lastLabelEnd = labelX + labelWidth;
        }
    }
}

void TimelinePanel::drawTrackGrid(EditorFrameContext const& ctx, Layout const& layout, TimelineScale const& scale) {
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
    EditorFrameContext const&  ctx,
    Layout const&        layout,
    TimelineScale const& scale,
    bool                 allowInput
) {
    int const total = ctx.state.totalTicks;
    if (total <= 0) return;
    // Unset means "whole replay", so nothing is drawn until the user marks a point.
    int const storedIn  = ctx.ui.exportUi.startTick.value_or(-1);
    int const storedOut = ctx.ui.exportUi.endTick.value_or(-1);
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
                ctx.dispatch(state::editor::actions::ClearExportRange{});
            } else if (finalIn < finalOut && (finalIn != storedIn || finalOut != storedOut)) {
                ctx.dispatch(state::editor::actions::SetExportRange{finalIn, finalOut});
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

void TimelinePanel::drawRangeBar(EditorFrameContext const& ctx, Layout const& layout, bool allowInput) {
    auto const& state     = ctx.state;
    auto*       drawList  = ImGui::GetWindowDrawList();
    float const barTop    = layout.bodyBottom;
    float const barLeft   = layout.canvasLeft;
    float const barWidth  = layout.canvasWidth;
    float const barHeight = layout.fullMax.y - barTop;
    if (barHeight <= 4.0f) return;

    drawList->AddRectFilled({layout.fullMin.x, barTop}, {layout.fullMax.x, layout.fullMax.y}, theme::kTimelineBg);
    drawList->AddLine({layout.fullMin.x, barTop}, {layout.fullMax.x, barTop}, theme::kBorderSubtle);

    float const uiScale = metrics::scale();
    float const centreY = (barTop + 1.0f + layout.fullMax.y) * 0.5f;

    if (barWidth <= 8.0f) return;

    // The thumb is the visible window over the whole replay: its end handles scale, the body pans.
    float const windowSpan  = std::clamp(1.0f / std::max(kMinZoomScale, mZoomScale), 0.02f, 1.0f);
    float const maxScroll   = maxScrollFor(layout.canvasWidth, mZoomScale, state.totalTicks);
    float const windowStart = maxScroll > 0.0f ? (mScrollX / maxScroll) * (1.0f - windowSpan) : 0.0f;
    // Thin bar whose ends carry ring handles centred on the window edges.
    bool const  touch = ctx.uiMetrics.isTouch();
    float const radius =
        touch ? std::max(5.5f * uiScale, barHeight * 0.28f) : std::clamp(barHeight * 0.25f, 4.0f, 5.5f * uiScale);
    float const thumbH    = std::max(3.0f, radius * 1.1f);
    float const top       = centreY - thumbH * 0.5f;
    float const bottom    = centreY + thumbH * 0.5f;
    float const rounding  = thumbH * 0.5f;
    float const ring      = std::max(1.5f, 1.5f * uiScale);
    float const handleW   = touch ? std::max(radius + 2.0f * uiScale, 16.0f * uiScale) : (radius + 2.0f * uiScale);
    float const minThumb  = handleW * 2.0f + 6.0f * uiScale;
    float const endInset  = radius + ring + std::round((touch ? 8.0f : 6.0f) * uiScale);
    float const railLeft  = barLeft + endInset;
    float const railWidth = std::max(1.0f, barWidth - endInset * 2.0f);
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
        drawList->AddCircleFilled({centreX, centreY}, r, theme::kTimelineBg);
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
    if (barHovered && mRangeDragMode == 0 && state.totalTicks > 0) {
        float const wheel = ImGui::GetIO().MouseWheel;
        if (std::abs(wheel) > 0.001f) {
            float const fitPpt     = layout.canvasWidth / static_cast<float>(std::max(1, state.totalTicks));
            float const oldPpt     = fitPpt * mZoomScale;
            float const hoverNorm  = std::clamp((mouse.x - railLeft) / railWidth, 0.0f, 1.0f);
            float const anchorTick = hoverNorm * static_cast<float>(state.totalTicks);
            float const anchorScreenT =
                (mouse.x >= winLeft && mouse.x <= winRight)
                    ? std::clamp((anchorTick * oldPpt - mScrollX) / layout.canvasWidth, 0.0f, 1.0f)
                    : 0.5f;
            mZoomScale =
                std::clamp(mZoomScale * (wheel > 0.0f ? kZoomStep : 1.0f / kZoomStep), kMinZoomScale, kMaxZoomScale);
            float const nextPpt       = fitPpt * mZoomScale;
            float const nextMaxScroll = maxScrollFor(layout.canvasWidth, mZoomScale, state.totalTicks);
            mScrollX = std::clamp(anchorTick * nextPpt - anchorScreenT * layout.canvasWidth, 0.0f, nextMaxScroll);
        }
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
