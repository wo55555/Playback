#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/SettingsSchema.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/editing/ClipOps.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;

namespace details_detail {

bool isCameraFullRangeDefault(state::editing::model::CameraEntity const& cam, int totalTicks) noexcept {
    return totalTicks > 0 && cam.clips.size() == 1 && cam.clips[0].inTick == 0 && cam.clips[0].outTick == totalTicks
        && cam.clips[0].exportEnabled;
}

std::string interpolationName(state::editing::model::CameraInterpolationType interpolation) {
    using Interpolation = state::editing::model::CameraInterpolationType;
    switch (interpolation) {
    case Interpolation::Linear:
        return "playback.refactorEditor.details.interpolationType.linear"_tr();
    case Interpolation::EaseIn:
        return "playback.refactorEditor.details.interpolationType.easeIn"_tr();
    case Interpolation::EaseOut:
        return "playback.refactorEditor.details.interpolationType.easeOut"_tr();
    case Interpolation::EaseInOut:
        return "playback.refactorEditor.details.interpolationType.easeInOut"_tr();
    case Interpolation::Hold:
        return "playback.refactorEditor.details.interpolationType.hold"_tr();
    case Interpolation::Hermite:
        return "playback.refactorEditor.details.interpolationType.hermite"_tr();
    case Interpolation::CubicBezier:
        return "playback.refactorEditor.details.interpolationType.cubicBezier"_tr();
    case Interpolation::Smooth:
    default:
        return "playback.refactorEditor.details.interpolationType.smooth"_tr();
    }
}

float measureLabelColumn(std::initializer_list<std::string> labels, float minWidth) {
    float const scale = metrics::scale();
    float       width = minWidth * scale;
    for (auto const& label : labels) {
        width = std::max(width, ImGui::CalcTextSize(label.c_str()).x + 10.0f * scale);
    }
    float const maxWidth = std::max(minWidth * scale, ImGui::GetContentRegionAvail().x * 0.44f);
    return std::min(width, maxWidth);
}

bool vectorInput2(char const* id, float (&values)[2], std::array<char const*, 2> const& labels, char const* format) {
    bool        edited = false;
    float const scale  = metrics::scale();
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {2.5f * scale, 1.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {3.0f * scale, 2.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {3.0f * scale, 3.5f * scale});
    if (ImGui::BeginTable("##axes2", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
        ImGui::TableNextRow();
        for (int axis = 0; axis < 2; ++axis) {
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", labels[axis]);
        }
        ImGui::TableNextRow();
        for (int axis = 0; axis < 2; ++axis) {
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::PushID(axis);
            ImGui::InputFloat("##value", &values[axis], 0.0f, 0.0f, format);
            edited |= ImGui::IsItemDeactivatedAfterEdit();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar(3);
    ImGui::PopID();
    return edited;
}

std::string formatMinecraftClock(int ticks) {
    int const clamped      = std::max(0, ticks);
    int const day          = clamped / state::editing::model::DayCycleTicks;
    int const tickInDay    = clamped % state::editing::model::DayCycleTicks;
    int const totalMinutes = ((tickInDay * 1440) / state::editing::model::DayCycleTicks + 360) % 1440;
    int const hour         = totalMinutes / 60;
    int const minute       = totalMinutes % 60;
    char      buf[32]{};
    if (day > 0) {
        std::snprintf(buf, sizeof(buf), "+%dd %02d:%02d", day, hour, minute);
    } else {
        std::snprintf(buf, sizeof(buf), "%02d:%02d", hour, minute);
    }
    return std::string(buf);
}

std::string weatherModeLabel(state::editing::model::WeatherOverride mode) {
    using Mode = state::editing::model::WeatherOverride;
    switch (mode) {
    case Mode::Recorded:
        return "playback.refactorEditor.worldEnv.weatherRecorded"_tr();
    case Mode::Clear:
        return "playback.refactorEditor.worldEnv.weatherClear"_tr();
    case Mode::Overcast:
        return "playback.refactorEditor.worldEnv.weatherOvercast"_tr();
    case Mode::Rain:
        return "playback.refactorEditor.worldEnv.weatherRain"_tr();
    case Mode::Snow:
        return "playback.refactorEditor.worldEnv.weatherSnow"_tr();
    case Mode::Thunder:
        return "playback.refactorEditor.worldEnv.weatherThunder"_tr();
    }
    return "playback.refactorEditor.worldEnv.weatherRecorded"_tr();
}

void drawSeekHeaderSlot(EditorFrameContext const& ctx, int tick) {
    if (widgets::iconButton(
            "##seek-keyframe",
            ICON_CLOCK,
            "playback.refactorEditor.details.seekToKeyframeTip"_tr().c_str(),
            ctx.state.currentTick != tick
        )) {
        ctx.dispatch(state::editor::actions::SeekTo{tick});
    }
}


void drawLockedHint() {
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s  %s", ICON_LOCK, "playback.refactorEditor.details.locked"_tr().c_str());
    ImGui::PopTextWrapPos();
}

} // namespace details_detail

using namespace details_detail;

namespace {

void drawTopSpecularHighlight(ImDrawList* drawList, ImVec2 minPos, ImVec2 maxPos, float rounding, ImU32 color) {
    if ((color & IM_COL32_A_MASK) == 0u) return;
    float const clipBottom = std::min(maxPos.y, minPos.y + std::max(2.0f, rounding * 0.35f));
    drawList->PushClipRect({minPos.x, minPos.y}, {maxPos.x, clipBottom}, true);
    drawList->AddRect({minPos.x + 0.5f, minPos.y + 0.5f}, {maxPos.x - 0.5f, maxPos.y - 0.5f}, color, rounding, 0, 1.0f);
    drawList->PopClipRect();
}

void drawGhostCloseButton(
    ImDrawList* drawList,
    ImVec2      closeMin,
    ImVec2      closeMax,
    float       scale,
    bool        hovered,
    bool        active
) {
    float const  closeW = closeMax.x - closeMin.x;
    float const  closeH = closeMax.y - closeMin.y;
    ImVec2 const centre = {closeMin.x + closeW * 0.5f, closeMin.y + closeH * 0.5f};
    if (hovered || active) {
        float const visualSize = std::max(1.0f, std::min(closeW, closeH) - 8.0f * scale);
        float const half       = visualSize * 0.5f;
        drawList->AddRectFilled(
            {centre.x - half, centre.y - half},
            {centre.x + half, centre.y + half},
            IM_COL32(0xff, 0xff, 0xff, active ? 0x22 : 0x14),
            half
        );
    }
    widgets::drawIconAtCentre(drawList, ICON_CLOSE, centre, (hovered || active) ? theme::kText : theme::kTextDim);
}

[[nodiscard]] std::string pathToUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return {reinterpret_cast<char const*>(u8.data()), u8.size()};
}

void drawCompactCameraControls(EditorFrameContext const& ctx) {
    bool const autoPreview = ctx.ui.autoPreviewEnabled;
    if (property::switchRow(
            "##toggle-auto-preview",
            "playback.refactorEditor.viewport.autoPreview"_tr(),
            autoPreview,
            true,
            metrics::control()
        )) {
        ctx.dispatch(state::editor::actions::SetAutoPreviewEnabled{!autoPreview});
    }

    ImGui::TextUnformatted("playback.refactorEditor.viewport.guides"_tr().c_str());
    float const gap   = ImGui::GetStyle().ItemSpacing.x;
    float const chipW = std::max(1.0f, (ImGui::GetContentRegionAvail().x - 2.0f * gap) / 3.0f);
    auto        next  = ctx.ui.compositionGuides;
    auto guideChip = [&](std::string const& label, bool& active) {
        if (property::choiceChip(label.c_str(), active, chipW)) {
            active = !active;
            ctx.dispatch(state::editor::actions::SetCompositionGuides{next});
        }
    };
    guideChip("playback.refactorEditor.viewport.guideThirds"_tr(), next.thirds);
    ImGui::SameLine();
    guideChip("playback.refactorEditor.viewport.guideCentre"_tr(), next.centre);
    ImGui::SameLine();
    guideChip("playback.refactorEditor.viewport.guideSafe"_tr(), next.safe);
    property::separator();
}

} // namespace

void DetailsPanel::resetAudioDrafts() {
    mAudioTrackNameId.clear();
    mAudioTrackNameBuffer.fill('\0');
    mAudioTrackNameEditing = false;
    mAudioTrackVolumeDragId.clear();
    mAudioTrackVolumeDragging  = false;
    mAudioTrackVolumeDragValue = 1.0f;
    mAudioClipPathId.clear();
    mAudioClipPathBuffer.fill('\0');
    mAudioClipPathEditing = false;
    mAudioClipVolumeDragId.clear();
    mAudioClipVolumeDragging  = false;
    mAudioClipVolumeDragValue = 1.0f;
}

void DetailsPanel::resetSelectionDrafts() {
    mMarkerLabelId.clear();
    mMarkerLabelBuffer.fill('\0');
    mMarkerLabelEditing = false;
    mBezierDragCameraId.clear();
    mBezierDragTick   = -1;
    mBezierDragHandle = 0;
    mLookAtOffsetDragCameraId.clear();
    mLookAtOffsetDragTick  = -1;
    mLookAtOffsetDragging  = false;
    mLookAtOffsetDragValue = 0.0f;
    mSpeedKeyDragging      = false;
    mSpeedKeyDragTick      = -1;
    mSpeedBezierDragHandle = 0;
    mSpeedBezierDragTick   = -1;
    mFreezeDelayDragging   = false;
    mFreezeDelayDragTick   = -1;
    mTimelapseTextTick.reset();
    mTimelapseTextBuffer.fill('\0');
    mTimelapseTextEditing      = false;
    mTimeOfDayKeyDragging      = false;
    mTimeOfDayKeyDragTick      = -1;
    mTimeOfDayBezierDragHandle = 0;
    mTimeOfDayBezierDragTick   = -1;
    resetAudioDrafts();
}

void DetailsPanel::draw(EditorFrameContext const& ctx) {
    draw(ctx, ctx.uiMetrics.isCompact() ? ChromeMode::CompactTabs : ChromeMode::VerticalRail, nullptr);
}

void DetailsPanel::draw(EditorFrameContext const& ctx, ChromeMode chrome, bool* closeRequested) {
    std::optional<PendingAudioPick::Result> pendingAudioPick;
    {
        std::lock_guard lock(mPendingAudioPick->mutex);
        pendingAudioPick = std::move(mPendingAudioPick->result);
        mPendingAudioPick->result.reset();
    }
    if (pendingAudioPick && ctx.state.project) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*ctx.state.project, pendingAudioPick->trackId);
        if (track && !track->locked) {
            if (pendingAudioPick->kind == PendingAudioPick::Kind::AddClip) {
                EditorAction action{EditorActionType::AddAudioClip};
                action.id   = pendingAudioPick->trackId;
                action.path = std::move(pendingAudioPick->path);
                action.tick = std::clamp(pendingAudioPick->tick, 0, std::max(0, ctx.state.totalTicks));
                ctx.submitAction(std::move(action));
            } else {
                auto const* clip = state::editing::ClipOps::findAudioClip(*track, pendingAudioPick->clipId);
                if (clip) {
                    std::string const pickedUtf8 = pathToUtf8(pendingAudioPick->path);
                    if (mAudioClipPathId == clip->id) {
                        mAudioClipPathBuffer = {};
                        pickedUtf8.copy(mAudioClipPathBuffer.data(), mAudioClipPathBuffer.size() - 1);
                        mAudioClipPathEditing = false;
                    }
                    EditorAction action{EditorActionType::SetAudioClipProps};
                    action.id               = track->id;
                    action.secondaryId      = clip->id;
                    action.path             = std::move(pendingAudioPick->path);
                    action.trimStartSeconds = state::editing::model::clampAudioSeconds(clip->trimStartSeconds);
                    action.durationSeconds  = state::editing::model::clampAudioSeconds(clip->durationSeconds);
                    action.volume           = state::editing::model::clampAudioVolume(clip->volume);
                    action.muted            = clip->muted;
                    ctx.submitAction(std::move(action));
                }
            }
        }
    }

    for (auto const& entity : ctx.state.replayEntities) {
        if (!entity.label.empty()) mSeenEntities.insert_or_assign(entity.choice, std::pair{entity.label, entity.mob});
    }
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImVec2 const avail  = ImGui::GetContentRegionAvail();
    float const  scale  = metrics::scale();
    float        bodyX  = origin.x;
    float        bodyY  = origin.y;
    float        bodyW  = avail.x;
    float        bodyH  = avail.y;
    switch (chrome) {
    case ChromeMode::CompactTabs: {
        float const touchMinH = std::max(
            std::round(44.0f * std::max(scale, ctx.uiMetrics.dpiScale)),
            std::round(ctx.uiMetrics.minHitSizePx)
        );
        float const headerH =
            ctx.uiMetrics.isTouch() ? touchMinH : std::max(metrics::controlRow(), std::round(36.0f * scale));
        drawCompactHeader(ctx, avail.x, headerH, closeRequested);
        bodyY = origin.y + headerH;
        bodyH = std::max(1.0f, avail.y - headerH);
        break;
    }
    case ChromeMode::DrawerHeader: {
        float const touchMinH = std::max(
            std::round(44.0f * std::max(scale, ctx.uiMetrics.dpiScale)),
            std::round(ctx.uiMetrics.minHitSizePx)
        );
        float const headerH = ctx.uiMetrics.isTouch() ? touchMinH : std::round(36.0f * scale);
        drawDrawerHeader(ctx, avail.x, headerH, closeRequested);
        bodyY = origin.y + headerH;
        bodyH = std::max(1.0f, avail.y - headerH);
        break;
    }
    case ChromeMode::TopTabs: {
        float const headerH = std::round(38.0f * scale);
        drawTopTabs(ctx, avail.x, headerH);
        bodyY = origin.y + headerH;
        bodyH = std::max(1.0f, avail.y - headerH);
        break;
    }
    case ChromeMode::VerticalRail:
    default: {
        float const railW = metrics::rail();
        drawRail(ctx, railW, avail.y);
        bodyX = origin.x + railW;
        bodyW = std::max(1.0f, avail.x - railW);
        break;
    }
    }

    state::editor::InspectorPage const effectivePage = (mPage == state::editor::InspectorPage::World)
                                                         ? state::editor::InspectorPage::World
                                                         : state::editor::InspectorPage::Selection;

    ImGui::SetCursorScreenPos({bodyX, bodyY});
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        {theme::kInspectorPaddingX * scale, theme::kInspectorPaddingY * scale}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.0f * scale, 7.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.0f * scale, 5.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kFrameRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    float const scrollbarSize = std::round(theme::kInspectorScrollbar * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, scrollbarSize);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, scrollbarSize * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonSubtleBorder);
    std::string selectionKey;
    if (effectivePage == state::editor::InspectorPage::Selection) {
        if (!ctx.selection.hasSelection()) {
            selectionKey = "none";
        } else {
            for (std::string const& id : ctx.selection.selectedIds()) {
                if (!selectionKey.empty()) selectionKey.push_back('|');
                selectionKey += id;
            }
            selectionKey += "#k" + std::to_string(ctx.selection.keyframeCount());
            selectionKey += "#c" + std::to_string(ctx.selection.clipCutCount());
        }
    }
    if (effectivePage != mLastDrawnPage
        || (effectivePage == state::editor::InspectorPage::Selection && selectionKey != mLastSelectionKey)) {
        ImGui::SetNextWindowScroll({-1.0f, 0.0f});
        mLastDrawnPage    = effectivePage;
        mLastSelectionKey = std::move(selectionKey);
    }
    ImGui::BeginChild("##InspectorBody", {std::max(1.0f, bodyW), bodyH}, ImGuiChildFlags_AlwaysUseWindowPadding);
    if (chrome == ChromeMode::TopTabs && ctx.ui.activeModal == state::editor::EditorModal::CompactMenu
        && effectivePage == state::editor::InspectorPage::Selection) {
        drawCompactCameraControls(ctx);
    }

    if (!ctx.state.project) {
        resetSelectionDrafts();
        mCameraShakeDrafts.clear();
        mDaytimeOverrideDragging = false;
        widgets::noActiveProjectPlaceholder();
    } else {
        if (effectivePage != state::editor::InspectorPage::Selection) {
            resetSelectionDrafts();
        }
        if (effectivePage != state::editor::InspectorPage::World) {
            mDaytimeOverrideDragging = false;
        }
        switch (effectivePage) {
        case state::editor::InspectorPage::World:
            drawWorldPage(ctx);
            break;
        case state::editor::InspectorPage::Selection:
        default:
            drawSelectionPage(ctx);
            break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(7);
}

void DetailsPanel::drawRail(EditorFrameContext const& ctx, float width, float height) {
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();
    float const  scale    = metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, theme::kSurfaceBase);
    drawList->AddLine({origin.x + 0.5f, origin.y}, {origin.x + 0.5f, origin.y + height}, theme::kBorderSubtle);
    drawList->AddLine(
        {origin.x + width - 0.5f, origin.y},
        {origin.x + width - 0.5f, origin.y + height},
        theme::kBorderSubtle
    );

    struct Entry {
        state::editor::InspectorPage page;
        char const*                  icon;
        std::string                  tooltip;
        bool                         enabled;
    };
    std::array const entries{
        Entry{
              state::editor::InspectorPage::Selection,
              ICON_PANEL_LEFT,                                     "playback.refactorEditor.inspector.selection"_tr(),
              true
        },
        Entry{state::editor::InspectorPage::World,     ICON_WORLD, "playback.refactorEditor.inspector.world"_tr(),     true},
    };

    state::editor::InspectorPage const effectivePage = (mPage == state::editor::InspectorPage::World)
                                                         ? state::editor::InspectorPage::World
                                                         : state::editor::InspectorPage::Selection;

    float const button = metrics::iconButton();
    float const gap    = std::round(4.0f * scale);
    float const btnX   = std::round(origin.x + (width - button) * 0.5f);
    float       y      = origin.y + std::round(6.0f * scale);
    for (auto const& entry : entries) {
        bool const   active = effectivePage == entry.page;
        ImVec2 const btnMin{btnX, y};
        ImGui::SetCursorScreenPos(btnMin);
        ImGui::PushID(static_cast<int>(entry.page));
        ImGui::BeginDisabled(!entry.enabled);
        bool const clicked = ImGui::InvisibleButton("rail", {button, button});
        bool const hovered = ImGui::IsItemHovered();
        bool const held    = ImGui::IsItemActive();
        ImGui::EndDisabled();
        widgets::itemTooltip(entry.tooltip.c_str());
        ImGui::PopID();
        if (clicked && entry.enabled) {
            mPage = entry.page;
            ctx.dispatch(state::editor::actions::SetInspectorPage{entry.page});
        }

        ImU32 const iconCol =
            widgets::drawRailButtonChrome(drawList, btnMin, button, active, hovered, held, entry.enabled);
        widgets::drawIconAtCentre(drawList, entry.icon, {btnX + button * 0.5f, y + button * 0.5f}, iconCol);
        y += button + gap;
    }
}

void DetailsPanel::drawTopTabs(EditorFrameContext const& ctx, float width, float height) {
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();
    float const  scale    = metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, theme::kSurfaceBase);
    drawList->AddLine(
        {origin.x, origin.y + height - 1.0f},
        {origin.x + width, origin.y + height - 1.0f},
        theme::kBorder,
        1.0f
    );

    struct Entry {
        state::editor::InspectorPage page;
        std::string                  label;
        float                        minX{};
        float                        maxX{};
        float                        width{};
        bool                         hovered{};
        bool                         held{};
    };
    std::array entries{
        Entry{state::editor::InspectorPage::Selection, "playback.refactorEditor.inspector.selection"_tr()},
        Entry{state::editor::InspectorPage::World,     "playback.refactorEditor.inspector.world"_tr()    },
    };

    // Resolve all clicks before painting, including clicks on a tab after the previously active one.
    for (size_t i = 0; i < entries.size(); ++i) {
        auto& entry = entries[i];
        entry.minX  = std::round(origin.x + (width * static_cast<float>(i)) / static_cast<float>(entries.size()));
        entry.maxX  = std::round(origin.x + (width * static_cast<float>(i + 1)) / static_cast<float>(entries.size()));
        entry.width = std::max(1.0f, entry.maxX - entry.minX);

        ImGui::SetCursorScreenPos({entry.minX, origin.y});
        ImGui::PushID(static_cast<int>(entry.page));
        if (ImGui::InvisibleButton("##top-tab", {entry.width, height})) {
            mPage = entry.page;
            ctx.dispatch(state::editor::actions::SetInspectorPage{entry.page});
        }
        entry.hovered = ImGui::IsItemHovered();
        entry.held    = ImGui::IsItemActive();
        ImGui::PopID();
    }

    using Page = state::editor::InspectorPage;
    Page const  effectivePage = mPage == Page::World ? Page::World : Page::Selection;
    float const underlineH    = std::max(2.0f, std::round(2.0f * scale));
    float const centreY       = origin.y + height * 0.5f;
    for (auto const& [page, label, tabMinX, tabMaxX, tabW, hovered, held] : entries) {
        bool const active = effectivePage == page;
        if (!active && (hovered || held)) {
            drawList->AddRectFilled(
                {tabMinX, origin.y},
                {tabMaxX, origin.y + height - 1.0f},
                IM_COL32(0xff, 0xff, 0xff, held ? 0x12 : 0x09)
            );
        }
        if (active) {
            drawList->AddRectFilled(
                {tabMinX, origin.y + height - underlineH},
                {tabMaxX, origin.y + height},
                theme::kAccent
            );
        }

        ImU32 const  textCol = active || hovered ? theme::kText : theme::kTextSecondary;
        ImVec2 const labelSz = ImGui::CalcTextSize(label.c_str());
        float const  labelX  = std::round(tabMinX + (tabW - labelSz.x) * 0.5f);
        float const  labelY  = widgets::textYForCentre(centreY, label.c_str());
        drawList->PushClipRect({tabMinX + 2.0f * scale, origin.y}, {tabMaxX - 2.0f * scale, origin.y + height}, true);
        drawList->AddText({labelX, labelY}, textCol, label.c_str());
        drawList->PopClipRect();
    }
}

void DetailsPanel::drawCompactHeader(EditorFrameContext const& ctx, float width, float height, bool* closeRequested) {
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();
    float const  scale    = metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, theme::kSurfaceBase);
    drawList->AddLine(
        {origin.x, origin.y + height - 1.0f},
        {origin.x + width, origin.y + height - 1.0f},
        theme::kBorderSubtle
    );

    struct Entry {
        state::editor::InspectorPage page;
        char const*                  icon;
        std::string                  label;
        std::string                  tooltip;
    };
    std::array const entries{
        Entry{
              state::editor::InspectorPage::Selection,
              ICON_PANEL_LEFT, "playback.refactorEditor.compactShell.tabSelection"_tr(),
              "playback.refactorEditor.inspector.selection"_tr(),
              },
        Entry{
              state::editor::InspectorPage::World,
              ICON_WORLD,                              "playback.refactorEditor.compactShell.tabWorld"_tr(),
              "playback.refactorEditor.inspector.world"_tr(),
              },
    };

    float const pad = 6.0f * scale;
    float const closeW =
        std::min(width * 0.24f, std::max(height, std::max(metrics::iconButton(), ctx.uiMetrics.minHitSizePx)));
    float const segLeft   = origin.x + pad;
    float const segTop    = origin.y + 4.0f * scale;
    float const segBottom = origin.y + height - 4.0f * scale;
    float const segRight  = std::max(segLeft + 4.0f, origin.x + width - closeW - pad);
    float const outerR    = 8.0f * scale;
    float const inset     = std::round(2.0f * scale);
    float const pillRound = std::max(2.0f, outerR - inset);
    float const innerLeft = segLeft + inset;
    float const innerW    = std::max(1.0f, (segRight - segLeft) - inset * 2.0f);
    float const innerTop  = segTop + inset;
    float const innerBot  = std::max(innerTop + 1.0f, segBottom - inset);
    float const tabW      = innerW / static_cast<float>(entries.size());
    float const labelGap  = 5.0f * scale;

    // Recessed segmented trough behind the 2 inspector page tabs.
    drawList->AddRectFilled({segLeft, segTop}, {segRight, segBottom}, theme::kInputBg, outerR);
    drawList->AddRect({segLeft, segTop}, {segRight, segBottom}, theme::kBorderSubtle, outerR, 0, 1.0f);

    state::editor::InspectorPage const effectivePage = (mPage == state::editor::InspectorPage::World)
                                                         ? state::editor::InspectorPage::World
                                                         : state::editor::InspectorPage::Selection;

    bool showLabels = width >= 300.0f * scale;
    if (showLabels) {
        for (auto const& entry : entries) {
            float const needW =
                metrics::iconGlyph() + labelGap + ImGui::CalcTextSize(entry.label.c_str()).x + 12.0f * scale;
            if (needW > tabW) {
                showLabels = false;
                break;
            }
        }
    }

    constexpr ImU32 kSegmentActiveBg = IM_COL32(0x25, 0x2c, 0x38, 0xff);
    for (size_t i = 0; i < entries.size(); ++i) {
        auto const& entry = entries[i];
        float const pillMinX =
            std::round(innerLeft + (innerW * static_cast<float>(i)) / static_cast<float>(entries.size()));
        float const pillMaxX =
            std::round(innerLeft + (innerW * static_cast<float>(i + 1)) / static_cast<float>(entries.size()));
        float const  segW = std::max(1.0f, pillMaxX - pillMinX);
        ImVec2 const pillMin{pillMinX, innerTop};
        ImVec2 const pillMax{pillMinX + segW, innerBot};
        bool const   active = effectivePage == entry.page;

        ImGui::SetCursorScreenPos({pillMinX, origin.y});
        ImGui::PushID(static_cast<int>(entry.page));
        if (ImGui::InvisibleButton("##compact-tab", {segW, height})) {
            mPage = entry.page;
            ctx.dispatch(state::editor::actions::SetInspectorPage{entry.page});
        }
        bool const hovered = ImGui::IsItemHovered();
        bool const held    = ImGui::IsItemActive();
        if (hovered) widgets::itemTooltip(entry.tooltip.c_str());
        ImGui::PopID();

        if (active) {
            drawList->AddRectFilled(pillMin, pillMax, kSegmentActiveBg, pillRound);
            drawTopSpecularHighlight(drawList, pillMin, pillMax, pillRound, theme::kTopHighlight);
            drawList->AddRect(pillMin, pillMax, theme::kBorder, pillRound, 0, 1.0f);
        } else if (hovered || held) {
            drawList->AddRectFilled(pillMin, pillMax, IM_COL32(0xff, 0xff, 0xff, held ? 0x16 : 0x0d), pillRound);
        }

        ImU32 const textCol = active ? theme::kText : (hovered ? theme::kTextSecondary : theme::kTextDim);
        ImU32 const iconCol = active ? theme::kAccent : textCol;
        float const centreY = (pillMin.y + pillMax.y) * 0.5f;
        drawList->PushClipRect({pillMin.x + 2.0f * scale, pillMin.y}, {pillMax.x - 2.0f * scale, pillMax.y}, true);
        if (showLabels && !entry.label.empty()) {
            float const  iconW   = metrics::iconGlyph();
            ImVec2 const labelSz = ImGui::CalcTextSize(entry.label.c_str());
            float const  totalW  = iconW + labelGap + labelSz.x;
            float const  startX  = std::round(pillMin.x + (segW - totalW) * 0.5f);
            widgets::drawIconAtCentre(drawList, entry.icon, {startX + iconW * 0.5f, centreY}, iconCol);
            float const labelY = widgets::textYForCentre(centreY, entry.label.c_str());
            drawList->AddText({startX + iconW + labelGap, labelY}, textCol, entry.label.c_str());
        } else {
            widgets::drawIconAtCentre(drawList, entry.icon, {pillMin.x + segW * 0.5f, centreY}, iconCol);
        }
        drawList->PopClipRect();
    }

    ImVec2 const closeMin{origin.x + width - closeW, origin.y};
    ImVec2 const closeMax{origin.x + width, origin.y + height};
    ImGui::SetCursorScreenPos(closeMin);
    if (ImGui::InvisibleButton("##compact-drawer-close", {closeW, height})) {
        if (closeRequested) *closeRequested = true;
        else ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
    }
    bool const closeHovered = ImGui::IsItemHovered();
    bool const closeActive  = ImGui::IsItemActive();
    if (closeHovered) widgets::itemTooltip("playback.refactorEditor.compactShell.close"_tr().c_str());
    drawGhostCloseButton(drawList, closeMin, closeMax, scale, closeHovered, closeActive);
}

void DetailsPanel::drawDrawerHeader(EditorFrameContext const& ctx, float width, float height, bool* closeRequested) {
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();
    float const  scale    = metrics::scale();

    // Frosted obsidian top header matching the rounded overlay drawer shell.
    float const drawerRound = 10.0f * scale;
    drawList->AddRectFilled(
        origin,
        {origin.x + width, origin.y + height},
        theme::withAlpha(theme::kSurfaceRaised, 0xf5),
        drawerRound,
        ImDrawFlags_RoundCornersTop
    );
    drawList->AddLine(
        {origin.x, origin.y + height - 1.0f},
        {origin.x + width, origin.y + height - 1.0f},
        theme::kBorderSubtle,
        1.0f
    );

    char const* pageIcon = ICON_PANEL_LEFT;
    std::string pageTitle;
    switch (mPage) {
    case state::editor::InspectorPage::World:
        pageIcon  = ICON_WORLD;
        pageTitle = "playback.refactorEditor.inspector.world"_tr();
        break;
    case state::editor::InspectorPage::Selection:
    default:
        pageIcon  = ICON_PANEL_LEFT;
        pageTitle = "playback.refactorEditor.inspector.selection"_tr();
        break;
    }

    float const padX = 12.0f * scale;
    float const closeW =
        std::min(width * 0.25f, std::max(height, ctx.uiMetrics.isTouch() ? ctx.uiMetrics.minHitSizePx : 32.0f * scale));
    float const centreY = origin.y + height * 0.5f;
    float const iconBox = metrics::iconGlyph();

    widgets::drawIconAtCentre(drawList, pageIcon, {origin.x + padX + iconBox * 0.5f, centreY}, theme::kAccent);

    float const  titleX    = origin.x + padX + iconBox + 7.0f * scale;
    float const  titleMaxX = std::max(titleX + 1.0f, origin.x + width - closeW - 8.0f * scale);
    ImVec2 const titleSize = ImGui::CalcTextSize(pageTitle.c_str());

    std::string drawerPill;
    if (i18n::Catalog::instance().hasKey("playback.refactorEditor.inspector.overlayDrawer")) {
        drawerPill = "playback.refactorEditor.inspector.overlayDrawer"_tr();
    } else {
        std::string const locale = i18n::Catalog::instance().activeLocale();
        drawerPill = locale.starts_with("zh") ? "\xE6\xB5\xAE\xE5\xB1\x82\xE6\x8A\xBD\xE5\xB1\x89" : "Overlay";
    }

    ImFont* const font     = ImGui::GetFont();
    float const   pillFont = std::max(10.0f, std::round(ImGui::GetFontSize() * 0.80f));
    ImVec2 const  pillText =
        font->CalcTextSizeA(pillFont, FLT_MAX, 0.0f, drawerPill.data(), drawerPill.data() + drawerPill.size());
    float const pillPadX = 7.0f * scale;
    float const pillPadY = 2.0f * scale;
    float const pillW    = std::ceil(pillText.x + pillPadX * 2.0f);
    float const pillH    = std::ceil(pillFont + pillPadY * 2.0f);
    float const pillGap  = 8.0f * scale;
    bool const  showPill = (titleX + titleSize.x + pillGap + pillW) <= titleMaxX;

    drawList->PushClipRect(
        {titleX, origin.y},
        {showPill ? (titleMaxX - pillW - pillGap) : titleMaxX, origin.y + height},
        true
    );
    drawList->AddText({titleX, widgets::textYForCentre(centreY, pageTitle.c_str())}, theme::kText, pageTitle.c_str());
    drawList->PopClipRect();

    if (showPill) {
        float const  pillX   = titleX + titleSize.x + pillGap;
        float const  pillY   = std::round(centreY - pillH * 0.5f);
        ImVec2 const pillMin = {pillX, pillY};
        ImVec2 const pillMax = {pillX + pillW, pillY + pillH};
        float const  pillR   = pillH * 0.5f;
        drawList->AddRectFilled(pillMin, pillMax, IM_COL32(0xff, 0xff, 0xff, 0x0f), pillR);
        drawList->AddText(
            font,
            pillFont,
            {pillMin.x + pillPadX, pillMin.y + std::floor((pillH - pillText.y) * 0.5f)},
            theme::kTextSecondary,
            drawerPill.data(),
            drawerPill.data() + drawerPill.size()
        );
    }

    ImVec2 const closeMin{origin.x + width - closeW, origin.y};
    ImVec2 const closeMax{origin.x + width, origin.y + height};
    ImGui::SetCursorScreenPos(closeMin);
    if (ImGui::InvisibleButton("##drawer-header-close", {closeW, height})) {
        if (closeRequested) *closeRequested = true;
        else ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
    }
    bool const closeHovered = ImGui::IsItemHovered();
    bool const closeActive  = ImGui::IsItemActive();
    if (closeHovered) widgets::itemTooltip("playback.refactorEditor.compactShell.close"_tr().c_str());
    drawGhostCloseButton(drawList, closeMin, closeMax, scale, closeHovered, closeActive);
}

void DetailsPanel::drawSelectionPage(EditorFrameContext const& ctx) {
    auto const& selection = ctx.selection;

    if (drawClip(ctx)) return;
    if (drawCamera(ctx)) return;
    if (selection.keyframeCount() > 1) {
        if (drawKeyframes(ctx)) return;
    } else if (selection.keyframeCount() == 1) {
        if (drawKeyframe(ctx)) return;
    }
    if (selection.clipCutCount() > 0) {
        if (drawClipCuts(ctx)) return;
    }
    if (!selection.hasSelection()) {
        drawOverview(ctx);
        return;
    }

    if (drawMarker(ctx)) return;
    if (drawSpeedKeyframe(ctx)) return;
    if (drawSpeedTrack(ctx)) return;
    if (drawFreezeKeyframe(ctx)) return;
    if (drawFreezeTrack(ctx)) return;
    if (drawTimelapseKeyframe(ctx)) return;
    if (drawTimelapseTrack(ctx)) return;
    if (drawTimeOfDayKeyframes(ctx)) return;
    if (drawTimeOfDayKeyframe(ctx)) return;
    if (drawTimeOfDayTrack(ctx)) return;
    if (drawWeatherKeyframes(ctx)) return;
    if (drawWeatherKeyframe(ctx)) return;
    if (drawWeatherTrack(ctx)) return;
    if (drawAudioClip(ctx)) return;
    if (drawAudioTrack(ctx)) return;

    property::beginInspector(
        "playback.refactorEditor.inspector.selection"_tr(),
        "playback.refactorEditor.details.noSelection"_tr()
    );
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.noSelection"_tr().c_str());
}

void DetailsPanel::drawOverview(EditorFrameContext const& ctx) {
    auto const  project     = ctx.state.project;
    auto const  submit      = [&ctx](EditorAction action) { ctx.submitAction(std::move(action)); };
    auto const* activeScene = state::editing::ClipOps::activeScene(*project);

    std::string const                totalText = formatTick(project->totalTicks);
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText  = totalText;
    headerOpts.badgeColor = theme::kAccent;
    property::beginInspector(
        "playback.refactorEditor.details.overview"_tr(),
        activeScene ? activeScene->name : "playback.refactorEditor.details.selectionHint"_tr(),
        headerOpts
    );

    if (property::beginCard("##card-overview-summary", "playback.refactorEditor.details.overview"_tr().c_str())) {
        size_t clipCount    = 0;
        size_t enabledCount = 0;
        for (auto const& camera : project->cameras) {
            clipCount += camera.clips.size();
            for (auto const& clip : camera.clips) {
                if (clip.exportEnabled) ++enabledCount;
            }
        }
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.selectionHint"_tr().c_str());
        ImGui::PopTextWrapPos();
        property::separator();
        if (activeScene) {
            property::formattedRow("playback.refactorEditor.details.sceneName"_tr(activeScene->name));
        }
        property::formattedRow("playback.refactorEditor.details.total"_tr(formatTick(project->totalTicks)));
        property::formattedRow("playback.refactorEditor.details.cameras"_tr(project->cameras.size()));
        property::formattedRow("playback.refactorEditor.details.clipsSummary"_tr(clipCount, enabledCount));
        property::endCard();
    }

    if (property::beginCard("##card-overview-actions", "playback.refactorEditor.details.cardActions"_tr().c_str())) {
        std::string const addCameraLabel = "playback.refactorEditor.details.addFreeCamera"_tr();
        std::string const addSceneLabel  = "playback.refactorEditor.details.addScene"_tr();
        int const         createChoice   = property::actionButtonPair(
            {addCameraLabel.c_str(), ICON_CAMERA, property::ButtonVariant::Primary, true},
            {addSceneLabel.c_str(), ICON_ADD, property::ButtonVariant::Secondary, true}
        );
        if (createChoice == 0) {
            submit({EditorActionType::AddFreeCamera});
        } else if (createChoice == 1) {
            submit({EditorActionType::AddScene});
        }
        property::endCard();
    }

    property::beginDangerFooter();
    bool const canReset =
        project->totalTicks > 0 && !project->cameras.empty()
        && std::ranges::none_of(
            project->cameras,
            [](auto const& camera) {
                return camera.locked || std::ranges::any_of(camera.clips, &state::editing::model::Clip::locked);
            }
        )
        && std::ranges::any_of(project->cameras, [&](auto const& camera) {
               return !isCameraFullRangeDefault(camera, project->totalTicks);
           });
    if (property::actionButton(
            "playback.refactorEditor.details.resetClipsToFull"_tr().c_str(),
            canReset,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        submit({EditorActionType::ResetClipsToFullRange});
    }
    property::endDangerFooter();
}

void DetailsPanel::drawSettingsBody(EditorFrameContext const& ctx) { drawSettingsPage(ctx); }

void DetailsPanel::drawSettingsPage(EditorFrameContext const& ctx) {
    if (property::beginCard("##card-settings-ui-scale", "playback.refactorEditor.inspector.uiScale"_tr().c_str())) {
        struct Tier {
            core::ui::UiScaleTier tier;
            std::string           label;
        };
        float const                 scale          = metrics::scale();
        core::ui::UiScaleTier const current        = ctx.ui.uiScaleTier;
        bool const                  hasCustomScale = ctx.ui.uiScaleFactor > 0.0f;
        if (property::choiceChip(
                ("playback.refactorEditor.inspector.uiScaleAuto"_tr() + "##ui-scale-auto").c_str(),
                !hasCustomScale && current == core::ui::UiScaleTier::Auto,
                -1.0f,
                theme::kTextDim
            )) {
            ctx.dispatch(state::editor::actions::SetUiScaleTier{core::ui::UiScaleTier::Auto});
        }
        std::array const fixedTiers{
            Tier{core::ui::UiScaleTier::Small,  "playback.refactorEditor.inspector.uiScaleSmall"_tr() },
            Tier{core::ui::UiScaleTier::Medium, "playback.refactorEditor.inspector.uiScaleMedium"_tr()},
            Tier{core::ui::UiScaleTier::Large,  "playback.refactorEditor.inspector.uiScaleLarge"_tr() },
            Tier{core::ui::UiScaleTier::Huge,   "playback.refactorEditor.inspector.uiScaleHuge"_tr()  },
        };
        float const gap    = 4.0f * scale;
        float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        float const halfW  = (availW - gap) * 0.5f;
        bool        fits2  = true;
        for (auto const& entry : fixedTiers) {
            if (ImGui::CalcTextSize(entry.label.c_str()).x + 14.0f * scale > halfW) {
                fits2 = false;
                break;
            }
        }
        for (size_t i = 0; i < fixedTiers.size(); ++i) {
            auto const& entry = fixedTiers[i];
            bool const  right = fits2 && (i % 2 == 1);
            if (right) ImGui::SameLine(0.0f, gap);
            float const w = !fits2 ? -1.0f : (right ? -1.0f : std::floor(halfW));
            ImGui::PushID(static_cast<int>(entry.tier));
            if (property::choiceChip(
                    entry.label.c_str(),
                    !hasCustomScale && current == entry.tier,
                    w,
                    theme::kTextDim
                )) {
                ctx.dispatch(state::editor::actions::SetUiScaleTier{entry.tier});
            }
            ImGui::PopID();
        }
        float const effectiveScale =
            hasCustomScale
                ? core::ui::normalizeCustomUiScaleFactor(ctx.ui.uiScaleFactor)
                : (ctx.uiMetrics.isTouch() ? densityUiScaleTierFactor(current)
                                           : calculateReplayUIScale(current, ImGui::GetIO().DisplaySize.y));
        float percentValue = std::clamp(
            std::round(effectiveScale * 100.0f),
            core::ui::kMinUiScaleFactor * 100.0f,
            core::ui::kMaxUiScaleFactor * 100.0f
        );
        ImGui::Spacing();
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat(
                "##ui-scale-slider",
                &percentValue,
                core::ui::kMinUiScaleFactor * 100.0f,
                core::ui::kMaxUiScaleFactor * 100.0f,
                "%.0f%%",
                ImGuiSliderFlags_AlwaysClamp
            )) {
            float const snappedPercent = std::clamp(
                std::round(percentValue / 5.0f) * 5.0f,
                core::ui::kMinUiScaleFactor * 100.0f,
                core::ui::kMaxUiScaleFactor * 100.0f
            );
            ctx.dispatch(state::editor::actions::SetUiScaleFactor{snappedPercent / 100.0f});
        }
        if (!hasCustomScale && current == core::ui::UiScaleTier::Auto) {
            int const percent =
                ctx.uiMetrics.isTouch()
                    ? static_cast<int>(std::lround(ctx.uiMetrics.scale * 100.0f))
                    : static_cast<int>(calculateReplayUIScale(current, ImGui::GetIO().DisplaySize.y) * 100.0f);
            drawWrappedHint("playback.refactorEditor.inspector.uiScaleAutoHint"_tr(percent));
        }
        property::endCard();
    }

    {
        auto const& schema      = core::ui::playbackSettingsSchema();
        auto const  findSetting = [&](std::string_view id) -> core::ui::SettingDescriptor const* {
            auto const it =
                std::find_if(schema.begin(), schema.end(), [&](auto const& entry) { return entry.id == id; });
            return it != schema.end() ? &*it : nullptr;
        };
        auto const* layoutDesc = findSetting("ui.layoutPreference");
        auto const* inputDesc  = findSetting("ui.simulatedInputMode");
        if (layoutDesc || inputDesc) {
            std::string const cardTitle =
                layoutDesc ? playback::i18n::tr(layoutDesc->labelKey) : playback::i18n::tr(inputDesc->labelKey);
            if (property::beginCard("##card-settings-ui-layout", cardTitle.c_str())) {
                float const scale  = metrics::scale();
                float const gap    = 4.0f * scale;
                float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                float const halfW  = (availW - gap) * 0.5f;
                auto const  renderChoices =
                    [&](core::ui::SettingDescriptor const& desc, auto const& isSelected, auto const& onSelect) {
                        bool fits2 = desc.choices.size() > 1;
                        for (auto const& choice : desc.choices) {
                            if (ImGui::CalcTextSize(playback::i18n::tr(choice.labelKey).c_str()).x + 14.0f * scale
                                > halfW) {
                                fits2 = false;
                                break;
                            }
                        }
                        for (size_t i = 0; i < desc.choices.size(); ++i) {
                            auto const&       choice = desc.choices[i];
                            std::string const label  = playback::i18n::tr(choice.labelKey);
                            bool const        right  = fits2 && (i % 2 == 1);
                            if (right) ImGui::SameLine(0.0f, gap);
                            float const w =
                                !fits2 ? -1.0f
                                       : (right ? -1.0f : ((i + 1 == desc.choices.size()) ? -1.0f : std::floor(halfW)));
                            ImGui::PushID(static_cast<int>(i));
                            if (property::choiceChip(label.c_str(), isSelected(choice.value), w, theme::kTextDim)) {
                                onSelect(choice.value);
                            }
                            ImGui::PopID();
                        }
                    };
                if (layoutDesc) {
                    auto const currentPref = ctx.ui.layoutPreference;
                    ImGui::PushID("layout-pref");
                    renderChoices(
                        *layoutDesc,
                        [&](std::string_view val) { return currentPref == core::ui::layoutPreferenceFromName(val); },
                        [&](std::string_view val) {
                            ctx.dispatch(
                                state::editor::actions::SetLayoutPreference{core::ui::layoutPreferenceFromName(val)}
                            );
                        }
                    );
                    ImGui::PopID();
                    if (!layoutDesc->descriptionKey.empty()) {
                        drawWrappedHint(playback::i18n::tr(layoutDesc->descriptionKey));
                    }
                }
                if (layoutDesc && inputDesc) {
                    property::separator();
                }
                if (inputDesc) {
                    ImGui::TextDisabled("%s", playback::i18n::tr(inputDesc->labelKey).c_str());
                    auto const currentSim = ctx.ui.simulatedInputMode;
                    ImGui::PushID("sim-input");
                    renderChoices(
                        *inputDesc,
                        [&](std::string_view val) {
                            if (val == "auto") return !currentSim.has_value();
                            return currentSim == core::ui::inputModeFromName(val);
                        },
                        [&](std::string_view val) {
                            ctx.dispatch(
                                state::editor::actions::SetSimulatedInputMode{
                                    val == "auto" ? std::nullopt : core::ui::inputModeFromName(val)
                                }
                            );
                        }
                    );
                    ImGui::PopID();
                    if (!inputDesc->descriptionKey.empty()) {
                        drawWrappedHint(playback::i18n::tr(inputDesc->descriptionKey));
                    }
                }
                std::string const activeProfileLabel =
                    (ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact)
                        ? "playback.settings.ui.layoutPreference.compactTouch"_tr()
                        : "playback.settings.ui.layoutPreference.desktop"_tr();
                std::string const activeInputLabel = [&] {
                    switch (ctx.displayMetrics.activeInput) {
                    case core::ui::InputMode::Touch:
                        return "playback.settings.ui.simulatedInputMode.touch"_tr();
                    case core::ui::InputMode::Gamepad:
                        return "playback.settings.ui.simulatedInputMode.gamepad"_tr();
                    case core::ui::InputMode::MouseKeyboard:
                    default:
                        return "playback.settings.ui.simulatedInputMode.mouseKeyboard"_tr();
                    }
                }();
                drawWrappedHint("playback.settings.ui.activeStateHint"_tr(activeProfileLabel, activeInputLabel));
                property::endCard();
            }
        }
    }

    if (property::beginCard("##card-settings-view", "playback.refactorEditor.inspector.viewSettings"_tr().c_str())) {
        bool cameraPath = ctx.ui.cameraPathVisible;
        if (ImGui::Checkbox(("playback.refactorEditor.menu.cameraPath"_tr() + "##set-path").c_str(), &cameraPath))
            ctx.dispatch(state::editor::actions::ToggleCameraPath{});
        property::endCard();
    }

    if (property::beginCard(
            "##card-settings-shortcut-lens",
            "playback.refactorEditor.inspector.shortcutKeyframeLens"_tr().c_str()
        )) {
        struct LensOption {
            state::editor::ShortcutKeyframeLensMode mode;
            std::string                             label;
        };
        float const                                   scale   = metrics::scale();
        state::editor::ShortcutKeyframeLensMode const current = ctx.ui.shortcutKeyframeLensMode;
        std::array const                              options{
            LensOption{
                       state::editor::ShortcutKeyframeLensMode::MatchPreview,
                       "playback.refactorEditor.inspector.shortcutKeyframeLensMatchPreview"_tr()
            },
            LensOption{
                       state::editor::ShortcutKeyframeLensMode::FreeCamera,
                       "playback.refactorEditor.inspector.shortcutKeyframeLensFree"_tr()
            },
        };
        float const gap    = 4.0f * scale;
        float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        float const halfW  = (availW - gap) * 0.5f;
        bool        fits2  = true;
        for (auto const& entry : options) {
            if (ImGui::CalcTextSize(entry.label.c_str()).x + 14.0f * scale > halfW) {
                fits2 = false;
                break;
            }
        }
        for (size_t i = 0; i < options.size(); ++i) {
            auto const& entry = options[i];
            bool const  right = fits2 && (i % 2 == 1);
            if (right) ImGui::SameLine(0.0f, gap);
            float const w = !fits2 ? -1.0f : (right ? -1.0f : std::floor(halfW));
            ImGui::PushID(static_cast<int>(entry.mode));
            if (property::choiceChip(entry.label.c_str(), current == entry.mode, w, theme::kTextDim)) {
                ctx.dispatch(state::editor::actions::SetShortcutKeyframeLensMode{entry.mode});
            }
            ImGui::PopID();
        }
        drawWrappedHint("playback.refactorEditor.inspector.shortcutKeyframeLensHint"_tr());
        property::endCard();
    }


    if (property::beginCard(
            "##card-settings-resource-packs",
            "playback.refactorEditor.inspector.resourcePacks"_tr().c_str()
        )) {
        bool disabled = ctx.state.disableServerResourcePacks;
        if (ImGui::Checkbox(
                ("playback.refactorEditor.inspector.disableServerResourcePacks"_tr() + "##set-disable-server-packs")
                    .c_str(),
                &disabled
            )) {
            EditorAction action{EditorActionType::SetDisableServerResourcePacks};
            action.value = disabled;
            ctx.submitAction(std::move(action));
        }

        std::string statusText;
        switch (ctx.state.serverResourcePackStatus) {
        case core::replay::ServerResourcePackStatus::None:
            statusText = "playback.refactorEditor.inspector.serverPacksNoneHint"_tr();
            break;
        case core::replay::ServerResourcePackStatus::Skipped:
            statusText = "playback.refactorEditor.inspector.serverPacksSkippedHint"_tr();
            break;
        case core::replay::ServerResourcePackStatus::Loaded:
            statusText = "playback.refactorEditor.inspector.serverPacksLoadedHint"_tr();
            break;
        case core::replay::ServerResourcePackStatus::Failed:
            statusText = i18n::Catalog::instance().hasKey("playback.refactorEditor.inspector.serverPacksFailedHint")
                           ? "playback.refactorEditor.inspector.serverPacksFailedHint"_tr()
                           : "Failed to mount server resource packs for this replay.";
            break;
        case core::replay::ServerResourcePackStatus::Unavailable:
            statusText =
                i18n::Catalog::instance().hasKey("playback.refactorEditor.inspector.serverPacksUnavailableHint")
                    ? "playback.refactorEditor.inspector.serverPacksUnavailableHint"_tr()
                    : "Server resource packs are not supported by the current platform runtime.";
            break;
        }
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", statusText.c_str());
        ImGui::TextDisabled("%s", "playback.refactorEditor.inspector.disableServerResourcePacksHint"_tr().c_str());
        ImGui::PopTextWrapPos();

        property::separator();
        bool const exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
        if (property::actionButton(
                "playback.refactorEditor.inspector.reloadAtCurrentTick"_tr().c_str(),
                !exportActive,
                property::ButtonVariant::Secondary,
                ICON_REFRESH
            )) {
            ctx.submitAction({EditorActionType::ReloadReplayAtCurrentTick});
        }
        property::endCard();
    }

    if (property::beginCard(
            "##card-settings-record-indicator",
            "playback.recordControls.indicatorPosition"_tr().c_str()
        )) {
        using IndicatorPos = configuration::RecordingIndicatorPosition;
        struct OptionSpec {
            IndicatorPos     pos;
            std::string_view labelKey;
        };
        static constexpr std::array<OptionSpec, 3> kOptions{
            {
             {IndicatorPos::TopRight, "playback.recordControls.indicatorTopRight"},
             {IndicatorPos::TopLeft, "playback.recordControls.indicatorTopLeft"},
             {IndicatorPos::Hidden, "playback.recordControls.indicatorHidden"},
             }
        };
        struct LabelCache {
            std::string                locale;
            std::array<std::string, 3> labels;
        };
        static auto& cache = *new LabelCache();
        if (std::string const activeLocale = i18n::Catalog::instance().activeLocale();
            cache.locale != activeLocale || cache.labels[0].empty() || cache.labels[0] == kOptions[0].labelKey) {
            cache.locale = activeLocale;
            for (size_t i = 0; i < kOptions.size(); ++i) {
                cache.labels[i] = i18n::tr(kOptions[i].labelKey);
            }
        }
        float const        scale   = metrics::scale();
        IndicatorPos const current = screen::recordingIndicatorPosition();
        float const        gap     = 4.0f * scale;
        float const        availW  = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        float const        cellW   = (availW - gap * 2.0f) / 3.0f;
        bool               fits3   = true;
        for (auto const& label : cache.labels) {
            if (ImGui::CalcTextSize(label.c_str()).x + 12.0f * scale > cellW) {
                fits3 = false;
                break;
            }
        }
        for (size_t i = 0; i < kOptions.size(); ++i) {
            auto const& entry = kOptions[i];
            if (fits3 && i > 0) ImGui::SameLine(0.0f, gap);
            float const w = !fits3 ? -1.0f : (i == kOptions.size() - 1 ? -1.0f : std::floor(cellW));
            ImGui::PushID(static_cast<int>(entry.pos));
            if (property::choiceChip(cache.labels[i].c_str(), current == entry.pos, w, theme::kTextDim)) {
                screen::setRecordingIndicatorPosition(entry.pos);
                ctx.vm.setRecordingIndicatorPosition(entry.pos);
            }
            ImGui::PopID();
        }
        drawWrappedHint("playback.recordControls.indicatorPositionHint"_tr());
        property::endCard();
    }

    if (ctx.vm.hasAgentControl()
        && property::beginCard("##card-settings-agent-control", "Agent Control (MCP)")) {
        struct AgentControlCardCache {
            state::editor::EditorViewModel const* vm{nullptr};
            state::editor::AgentControlUiState    state{};
            int                                   portDraft{25695};
            bool                                  portDirty{false};
            double                                lastRefreshTime{-1.0};
            std::string                           copiedHint;
            double                                copiedUntil{0.0};
            bool                                  initialized{false};
        };
        static auto& cache = *new AgentControlCardCache();

        double const now = ImGui::GetTime();
        if (!cache.initialized || cache.vm != &ctx.vm || now < cache.lastRefreshTime
            || (now - cache.lastRefreshTime) >= 0.5) {
            bool const vmChanged = (cache.vm != &ctx.vm);
            cache.vm             = &ctx.vm;
            cache.state          = ctx.vm.queryAgentControl();
            cache.lastRefreshTime = now;
            if (vmChanged || !cache.portDirty) {
                cache.portDraft = (cache.state.port >= 1024 && cache.state.port <= 65535)
                                    ? cache.state.port
                                    : 25695;
                cache.portDirty = false;
            }
            if (vmChanged) {
                cache.copiedHint.clear();
                cache.copiedUntil = 0.0;
            }
            cache.initialized = true;
        }

        auto applyNow = [&](bool enabled, int port) {
            int const clampedPort = std::clamp(port, 1024, 65535);
            cache.state           = ctx.vm.applyAgentControl(enabled, clampedPort);
            cache.portDraft       = (cache.state.port >= 1024 && cache.state.port <= 65535)
                                      ? cache.state.port
                                      : clampedPort;
            cache.portDirty       = false;
            cache.lastRefreshTime = ImGui::GetTime();
        };

        bool enabled = cache.state.enabled;
        if (ImGui::Checkbox("Enable Agent Control (edit/export)##agent-control-enabled", &enabled)) {
            applyNow(enabled, cache.portDraft);
        }

        float const scale = metrics::scale();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Preferred Port");
        ImGui::SameLine(0.0f, 8.0f * scale);
        float const applyBtnW = std::max(56.0f * scale, ImGui::CalcTextSize("Apply").x + 16.0f * scale);
        float const inputW    = std::max(72.0f * scale, ImGui::GetContentRegionAvail().x - applyBtnW - 6.0f * scale);
        ImGui::SetNextItemWidth(inputW);
        int  portVal = cache.portDraft;
        bool commit  = ImGui::InputInt(
            "##agent-control-port",
            &portVal,
            0,
            0,
            ImGuiInputTextFlags_EnterReturnsTrue
        );
        if (portVal != cache.portDraft) {
            cache.portDraft = portVal;
            cache.portDirty = (cache.portDraft != cache.state.port);
        }
        ImGui::SameLine(0.0f, 6.0f * scale);
        if (ImGui::Button("Apply##agent-control-port-apply", {applyBtnW, 0.0f})) {
            commit = true;
        }
        if (commit) {
            applyNow(cache.state.enabled, cache.portDraft);
        }

        property::separator();
        property::textRow("Debug Scope", cache.state.debugEnabled ? "ON (config/env)" : "OFF");
        std::string const statusText =
            cache.state.running
                ? (cache.state.address.empty() ? std::string("Running") : ("Running (" + cache.state.address + ")"))
                : std::string("Stopped");
        property::textRow("Status", statusText.c_str());
        if (!cache.state.lastError.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme::kError), "%s", cache.state.lastError.c_str());
            ImGui::PopTextWrapPos();
        }
        if (cache.state.running && !cache.state.maskedToken.empty()) {
            property::textRow("Token", cache.state.maskedToken.c_str());
        } else {
            property::textRow("Token", cache.state.running ? "(hidden)" : "-");
        }

        if (cache.state.running) {
            property::separator();
            auto markCopied = [&](char const* what) {
                cache.copiedHint  = std::string("Copied ") + what;
                cache.copiedUntil = ImGui::GetTime() + 1.8;
            };
            if (property::actionButton(
                    "Copy Address",
                    !cache.state.address.empty(),
                    property::ButtonVariant::Secondary,
                    ICON_COPY
                )) {
                ImGui::SetClipboardText(cache.state.address.c_str());
                markCopied("address");
            }
            if (property::actionButton(
                    "Copy Instructions",
                    true,
                    property::ButtonVariant::Secondary,
                    ICON_COPY
                )) {
                std::string const instructions = ctx.vm.copyAgentControlAiInstructions();
                if (!instructions.empty()) {
                    ImGui::SetClipboardText(instructions.c_str());
                    markCopied("AI instructions");
                }
            }
            if (property::actionButton(
                    "Copy Claude Code Command",
                    true,
                    property::ButtonVariant::Secondary,
                    ICON_COPY
                )) {
                std::string const mcpCommand = ctx.vm.copyAgentControlMcpCommand();
                if (!mcpCommand.empty()) {
                    ImGui::SetClipboardText(mcpCommand.c_str());
                    markCopied("MCP command");
                }
            }
            if (!cache.copiedHint.empty() && ImGui::GetTime() < cache.copiedUntil) {
                ImGui::TextDisabled("%s", cache.copiedHint.c_str());
            }
        }

        drawWrappedHint(
            "Default OFF. Exposes loopback edit/export control when enabled; falls back to an ephemeral port on conflict. Debug scope is controlled only via config/env."
        );
        property::endCard();
    }
}

} // namespace playback::editor::ui
