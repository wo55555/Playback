#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/SettingsSchema.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"

#include <algorithm>
#include <array>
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

void drawSeekHeaderSlot(PanelContext const& ctx, int tick) {
    if (widgets::iconButton(
            "##seek-keyframe",
            ICON_CLOCK,
            "playback.refactorEditor.details.seekToKeyframeTip"_tr().c_str(),
            ctx.state.currentTick != tick
        )) {
        ctx.commands.seekTo(tick);
    }
}

void drawWrappedHint(std::string const& text) {
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", text.c_str());
    ImGui::PopTextWrapPos();
}

void drawNoticeLine(std::string const& text, ImU32 color, char const* icon) {
    ImGui::PushTextWrapPos(0.0f);
    if (icon && *icon != '\0') {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s  %s", icon, text.c_str());
    } else {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", text.c_str());
    }
    ImGui::PopTextWrapPos();
}

void drawLockedHint() {
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s  %s", ICON_LOCK, "playback.refactorEditor.details.locked"_tr().c_str());
    ImGui::PopTextWrapPos();
}

} // namespace details_detail

using namespace details_detail;

namespace {

[[nodiscard]] std::string pathToUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return {reinterpret_cast<char const*>(u8.data()), u8.size()};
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

void DetailsPanel::draw(PanelContext const& ctx) {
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

    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImVec2 const avail  = ImGui::GetContentRegionAvail();
    float const  railW  = metrics::rail();
    float const  scale  = metrics::scale();
    drawRail(railW, avail.y);

    ImGui::SetCursorScreenPos({origin.x + railW, origin.y});
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        {theme::kInspectorPaddingX * scale, theme::kInspectorPaddingY * scale}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6.0f * scale, 5.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f * scale, 4.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kFrameRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonSubtleBorder);
    ImGui::BeginChild(
        "##InspectorBody",
        {std::max(1.0f, avail.x - railW), avail.y},
        ImGuiChildFlags_AlwaysUseWindowPadding
    );
    std::string selectionKey;
    if (mPage == InspectorPage::Selection) {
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
    if (mPage != mLastDrawnPage || (mPage == InspectorPage::Selection && selectionKey != mLastSelectionKey)) {
        ImGui::SetScrollY(0.0f);
        mLastDrawnPage    = mPage;
        mLastSelectionKey = std::move(selectionKey);
    }

    if (!ctx.state.project) {
        resetSelectionDrafts();
        mCameraShakeDrafts.clear();
        mDaytimeOverrideDragging = false;
        widgets::noActiveProjectPlaceholder();
    } else {
        if (mPage != InspectorPage::Selection) {
            resetSelectionDrafts();
        }
        if (mPage != InspectorPage::Preview) {
            mDaytimeOverrideDragging = false;
        }
        switch (mPage) {
        case InspectorPage::Selection:
            drawSelectionPage(ctx);
            break;
        case InspectorPage::Export:
            drawExportPage(ctx);
            break;
        case InspectorPage::Preview:
            drawPreviewPage(ctx);
            break;
        case InspectorPage::Settings:
            drawSettingsPage(ctx);
            break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(5);
}

void DetailsPanel::drawRail(float width, float height) {
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();
    float const  scale    = metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, theme::kRailBg);
    drawList->AddLine({origin.x + width, origin.y}, {origin.x + width, origin.y + height}, theme::kBorder);

    struct Entry {
        InspectorPage page;
        char const*   icon;
        std::string   tooltip;
        bool          enabled;
    };
    std::array const entries{
        Entry{InspectorPage::Selection, ICON_PANEL_LEFT, "playback.refactorEditor.inspector.selection"_tr(), true},
        Entry{InspectorPage::Export,    ICON_EXPORT,     "playback.refactorEditor.inspector.export"_tr(),    true},
        Entry{InspectorPage::Preview,   ICON_EYE,        "playback.refactorEditor.inspector.preview"_tr(),   true},
        Entry{InspectorPage::Settings,  ICON_SETTINGS,   "playback.refactorEditor.inspector.settings"_tr(),  true},
    };

    float const button = metrics::iconButton();
    float const gap    = 4.0f * scale;
    float const barW   = std::max(2.0f, 2.5f * scale);
    float const insetY = 4.0f * scale;
    float       y      = origin.y + 6.0f * scale;
    for (auto const& entry : entries) {
        bool const active = mPage == entry.page;
        ImGui::SetCursorScreenPos({origin.x + (width - button) * 0.5f, y});
        ImGui::PushID(static_cast<int>(entry.page));
        if (widgets::iconToggle("rail", entry.icon, entry.tooltip.c_str(), active, entry.enabled)) mPage = entry.page;
        ImGui::PopID();
        if (active) {
            drawList->AddRectFilled(
                {origin.x + 1.0f, y + insetY},
                {origin.x + 1.0f + barW, y + button - insetY},
                theme::kRailActive,
                barW * 0.5f
            );
        }
        y += button + gap;
    }
}

void DetailsPanel::drawSelectionPage(PanelContext const& ctx) {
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

void DetailsPanel::drawOverview(PanelContext const& ctx) {
    auto const  project     = ctx.state.project;
    auto const  submit      = [&ctx](EditorAction action) { ctx.submitAction(std::move(action)); };
    auto const* activeScene = state::editing::ClipOps::activeScene(*project);

    std::string const                totalText = formatTick(project->totalTicks);
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kAccent;
    headerOpts.badgeText   = totalText;
    headerOpts.badgeColor  = theme::kAccent;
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

void DetailsPanel::drawExportPage(PanelContext const& ctx) {
    auto const& state        = ctx.state;
    auto const& status       = state.exportStatus;
    bool const  exportActive = exporting::isExportActive(status.state);

    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kAccent;
    property::beginInspector(
        "playback.refactorEditor.inspector.export"_tr(),
        state.capabilities.ffmpegVideoExport ? "playback.refactorEditor.export.mp4"_tr()
                                             : "playback.refactorEditor.export.pngSequence"_tr(),
        headerOpts
    );

    if (property::beginCard("##card-export-output", "playback.refactorEditor.export.output"_tr().c_str())) {
        // Mirrors what the export dialog will start with: its frame rate, I/O range (-1 means unset), and compiled
        // duration.
        int const totalTicks = std::max(0, state.totalTicks);
        int const exportIn   = ctx.commands.exportStartTick();
        int const exportOut  = ctx.commands.exportEndTick();
        int const rangeStart = std::clamp(exportIn, 0, totalTicks);
        int const rangeEnd   = exportOut < 0 ? totalTicks : std::clamp(exportOut, 0, totalTicks);
        int const fps        = std::max(1, ctx.commands.exportFps());
        property::textRow(
            "playback.refactorEditor.export.frameRate"_tr().c_str(),
            (std::to_string(fps) + " FPS").c_str()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.export.timeline"_tr().c_str());
        int const clampedRangeEnd = std::max(rangeStart, rangeEnd);
        {
            float const scale  = metrics::scale();
            float const gap    = 4.0f * scale;
            float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
            float const halfW  = (availW - gap) * 0.5f;
            ImGui::BeginDisabled(totalTicks <= 0 || state.currentTick == rangeStart);
            if (property::choiceChip(
                    ("playback.refactorEditor.export.startRangeChip"_tr(formatTick(rangeStart)) + "##export-jump-in")
                        .c_str(),
                    totalTicks > 0 && state.currentTick == rangeStart,
                    std::floor(halfW),
                    theme::kTextDim
                )) {
                ctx.commands.seekTo(rangeStart);
            }
            widgets::itemTooltip("playback.refactorEditor.timeline.jumpToInPoint"_tr().c_str());
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, gap);
            ImGui::BeginDisabled(totalTicks <= 0 || state.currentTick == clampedRangeEnd);
            if (property::choiceChip(
                    ("playback.refactorEditor.export.endRangeChip"_tr(formatTick(clampedRangeEnd))
                     + "##export-jump-out")
                        .c_str(),
                    totalTicks > 0 && state.currentTick == clampedRangeEnd,
                    -1.0f,
                    theme::kTextDim
                )) {
                ctx.commands.seekTo(clampedRangeEnd);
            }
            widgets::itemTooltip("playback.refactorEditor.timeline.jumpToOutPoint"_tr().c_str());
            ImGui::EndDisabled();
        }

        exporting::ExportSettings previewSettings;
        previewSettings.outputDirectory = ".";
        previewSettings.outputName      = "preview";
        bool const hasCustomRange       = exportIn >= 0 && exportOut > exportIn && exportOut <= totalTicks;
        previewSettings.startTick       = hasCustomRange ? exportIn : 0;
        previewSettings.endTick         = hasCustomRange ? exportOut : totalTicks;
        previewSettings.frameRate       = {fps, 1};
        previewSettings.resolutionX     = 1920;
        previewSettings.resolutionY     = 1080;
        previewSettings.ssaa            = 1;
        bool const hasSceneRange = exportIn >= 0 && exportOut > exportIn && (exportIn > 0 || exportOut < totalTicks);
        previewSettings.rangeMode =
            hasSceneRange ? exporting::ExportRangeMode::SequenceInOut : exporting::ExportRangeMode::EnabledClips;
        std::string durationText = "-";
        if (auto const compiled = exporting::ExportPlanCompiler::compile(previewSettings, *state.project)) {
            uint64_t const frameCount      = compiled.plan->frameCount;
            double const   durationSeconds = static_cast<double>(frameCount) / static_cast<double>(fps);
            durationText = "playback.refactorEditor.export.durationValue"_tr(durationSeconds, frameCount);
        }
        property::textRow("playback.refactorEditor.details.outputDuration"_tr().c_str(), durationText.c_str());
        if (!state.capabilities.ffmpegVideoExport) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s  %s", ICON_INFO, "playback.refactorEditor.export.ffmpegUnavailable"_tr().c_str());
            ImGui::PopTextWrapPos();
        }
        property::separator();
        if (property::actionButton(
                "playback.refactorEditor.inspector.openExportDialog"_tr().c_str(),
                state.capabilities.videoExport && !exportActive && state.totalTicks > 0,
                property::ButtonVariant::Primary,
                ICON_EXPORT
            )) {
            ctx.commands.openExportDialog();
        }
        property::endCard();
    }

    if (property::beginCard("##card-export-status", "playback.refactorEditor.inspector.exportStatus"_tr().c_str())) {
        if (status.state == exporting::ExportState::Idle) {
            ImGui::TextDisabled("%s", "playback.refactorEditor.export.state.idle"_tr().c_str());
        } else {
            if (status.totalFrames > 0) {
                auto const completed =
                    std::min(status.totalFrames, std::max(status.submittedFrames, status.writtenFrames));
                float const fraction = static_cast<float>(completed) / static_cast<float>(status.totalFrames);
                ImGui::ProgressBar(fraction, {-1.0f, ImGui::GetFontSize() + 6.0f * metrics::scale()});
            }
            if (!status.message.empty()) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(status.message.c_str());
                ImGui::PopTextWrapPos();
            }
            if (property::actionButton(
                    "playback.refactorEditor.export.cancel"_tr().c_str(),
                    exportActive,
                    property::ButtonVariant::Danger,
                    ICON_CLOSE
                )) {
                ctx.submitAction({EditorActionType::CancelExport});
            }
            if (status.state == exporting::ExportState::Completed && !status.outputPath.empty()
                && property::actionButton(
                    "playback.refactorEditor.export.showInFolder"_tr().c_str(),
                    true,
                    property::ButtonVariant::Secondary,
                    ICON_FOLDER_OPEN
                )) {
                playback::utils::revealInExplorer(status.outputPath);
            }
        }
        property::endCard();
    }
}

void DetailsPanel::drawPreviewPage(PanelContext const& ctx) {
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kTextDim;
    property::beginInspector(
        "playback.refactorEditor.inspector.preview"_tr(),
        "playback.refactorEditor.inspector.previewSubtitle"_tr(),
        headerOpts
    );

    // An export renders what these say, so they stay put while one is running.
    ImGui::BeginDisabled(exporting::isExportActive(ctx.state.exportStatus.state));

    if (property::beginCard("##card-preview-hud", "playback.refactorEditor.inspector.hud"_tr().c_str())) {
        struct Toggle {
            visuals::HudElement element;
            std::string         label;
        };
        std::array const toggles{
            Toggle{visuals::HudElement::Chat,       "playback.refactorEditor.inspector.hudChat"_tr()      },
            Toggle{visuals::HudElement::BossBar,    "playback.refactorEditor.inspector.hudBossBar"_tr()   },
            Toggle{visuals::HudElement::Title,      "playback.refactorEditor.inspector.hudTitle"_tr()     },
            Toggle{visuals::HudElement::Scoreboard, "playback.refactorEditor.inspector.hudScoreboard"_tr()},
            Toggle{visuals::HudElement::ActionBar,  "playback.refactorEditor.inspector.hudActionBar"_tr() },
            Toggle{visuals::HudElement::Hotbar,     "playback.refactorEditor.inspector.hudHotbar"_tr()    },
        };
        float const scale = metrics::scale();
        int const   cols  = ImGui::GetContentRegionAvail().x >= 180.0f * scale ? 2 : 1;
        if (cols == 2) {
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 2.0f * scale});
            if (ImGui::BeginTable("##hud-grid", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
                for (auto const& toggle : toggles) {
                    ImGui::TableNextColumn();
                    bool shown = ctx.commands.isHudElementShown(toggle.element);
                    ImGui::PushID(static_cast<int>(toggle.element));
                    if (ImGui::Checkbox((toggle.label + "##set-hud").c_str(), &shown))
                        ctx.commands.setHudElementShown(toggle.element, shown);
                    ImGui::PopID();
                    if (toggle.element == visuals::HudElement::Hotbar)
                        widgets::itemTooltip("playback.refactorEditor.inspector.hudHotbarHint"_tr().c_str());
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        } else {
            for (auto const& toggle : toggles) {
                bool shown = ctx.commands.isHudElementShown(toggle.element);
                ImGui::PushID(static_cast<int>(toggle.element));
                if (ImGui::Checkbox((toggle.label + "##set-hud").c_str(), &shown))
                    ctx.commands.setHudElementShown(toggle.element, shown);
                ImGui::PopID();
                if (toggle.element == visuals::HudElement::Hotbar)
                    widgets::itemTooltip("playback.refactorEditor.inspector.hudHotbarHint"_tr().c_str());
            }
        }
        drawWrappedHint("playback.refactorEditor.inspector.hudHint"_tr());
        property::endCard();
    }

    if (property::beginCard("##card-preview-nametags", "playback.refactorEditor.inspector.nameTags"_tr().c_str())) {
        struct Toggle {
            visuals::HudElement element;
            std::string         label;
        };
        std::array const toggles{
            Toggle{visuals::HudElement::PlayerNameTags, "playback.refactorEditor.inspector.nameTagsPlayers"_tr()},
            Toggle{visuals::HudElement::MobNameTags,    "playback.refactorEditor.inspector.nameTagsMobs"_tr()   },
        };
        float const scale = metrics::scale();
        int const   cols  = ImGui::GetContentRegionAvail().x >= 180.0f * scale ? 2 : 1;
        if (cols == 2) {
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 2.0f * scale});
            if (ImGui::BeginTable(
                    "##nametags-grid",
                    2,
                    ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX
                )) {
                for (auto const& toggle : toggles) {
                    ImGui::TableNextColumn();
                    bool shown = ctx.commands.isHudElementShown(toggle.element);
                    ImGui::PushID(static_cast<int>(toggle.element));
                    if (ImGui::Checkbox((toggle.label + "##set-nametag").c_str(), &shown))
                        ctx.commands.setHudElementShown(toggle.element, shown);
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        } else {
            for (auto const& toggle : toggles) {
                bool shown = ctx.commands.isHudElementShown(toggle.element);
                ImGui::PushID(static_cast<int>(toggle.element));
                if (ImGui::Checkbox((toggle.label + "##set-nametag").c_str(), &shown))
                    ctx.commands.setHudElementShown(toggle.element, shown);
                ImGui::PopID();
            }
        }
        drawWrappedHint("playback.refactorEditor.inspector.nameTagsHint"_tr());
        property::endCard();
    }

    if (property::beginCard("##card-preview-audio", "playback.refactorEditor.inspector.previewAudio"_tr().c_str())) {
        bool muted = ctx.commands.isPreviewAudioMuted();
        if (ImGui::Checkbox(("playback.refactorEditor.inspector.previewMute"_tr() + "##set-mute").c_str(), &muted))
            ctx.commands.setPreviewAudioMuted(muted);

        ImGui::BeginDisabled(muted);
        ImGui::TextUnformatted("playback.refactorEditor.inspector.previewVolume"_tr().c_str());
        float percent = ctx.commands.previewAudioVolume() * 100.0f;
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat("##set-preview-volume", &percent, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
            ctx.commands.setPreviewAudioVolume(percent / 100.0f, false);
        if (ImGui::IsItemDeactivatedAfterEdit()) ctx.commands.setPreviewAudioVolume(percent / 100.0f, true);
        ImGui::EndDisabled();

        bool silent = ctx.commands.isPreviewSilentWhilePaused();
        if (ImGui::Checkbox(
                ("playback.refactorEditor.inspector.previewSilentPaused"_tr() + "##set-silent-paused").c_str(),
                &silent
            ))
            ctx.commands.setPreviewSilentWhilePaused(silent);
        widgets::itemTooltip("playback.refactorEditor.inspector.previewSilentPausedHint"_tr().c_str());
        drawWrappedHint("playback.refactorEditor.inspector.previewAudioHint"_tr());
        property::endCard();
    }

    if (property::beginCard("##card-preview-world-env", "playback.refactorEditor.worldEnv.section"_tr().c_str())) {
        auto const project        = ctx.state.project;
        bool       daytimeEnabled = project->daytimeOverrideEnabled;
        if (ImGui::Checkbox(
                ("playback.refactorEditor.worldEnv.daytimeOverride"_tr() + "##world-daytime-override").c_str(),
                &daytimeEnabled
            )) {
            EditorAction action{EditorActionType::SetDaytimeOverride};
            action.value = daytimeEnabled;
            action.tick  = state::editing::model::clampTimeOfDayTicks(project->daytimeOverrideTicks);
            ctx.submitAction(std::move(action));
        }
        if (keyframe::hasActiveTimeOfDayTrack(*project)) {
            drawWrappedHint("playback.refactorEditor.worldEnv.daytimeTrackActiveHint"_tr());
        }
        if (project->daytimeOverrideEnabled) {
            int const displayedDaytime =
                mDaytimeOverrideDragging ? mDaytimeOverrideDragValue : project->daytimeOverrideTicks;
            auto const submitDaytime = [&](int nextTicks) {
                int const clamped = state::editing::model::clampTimeOfDayTicks(nextTicks);
                if (clamped != project->daytimeOverrideTicks) {
                    EditorAction action{EditorActionType::SetDaytimeOverride};
                    action.value = true;
                    action.tick  = clamped;
                    ctx.submitAction(std::move(action));
                }
            };
            int daytimeInput = displayedDaytime;
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderInt(
                    "##world-daytime-ticks",
                    &daytimeInput,
                    state::editing::model::MinTimeOfDayTicks,
                    state::editing::model::DayCycleTicks,
                    "%d"
                )) {
                if (ImGui::IsItemActive()) {
                    mDaytimeOverrideDragging  = true;
                    mDaytimeOverrideDragValue = state::editing::model::clampTimeOfDayTicks(daytimeInput);
                }
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                mDaytimeOverrideDragging = false;
                submitDaytime(daytimeInput);
            } else if (!ImGui::IsItemActive() && mDaytimeOverrideDragging) {
                mDaytimeOverrideDragging = false;
            }
            property::textRow(
                "playback.refactorEditor.timeOfDay.clockLabel"_tr().c_str(),
                formatMinecraftClock(displayedDaytime).c_str()
            );
            drawTimeOfDayPresetChips("world-daytime-presets", displayedDaytime, submitDaytime, theme::kTextDim);
        } else {
            mDaytimeOverrideDragging = false;
        }
        drawWrappedHint("playback.refactorEditor.worldEnv.daytimeOverrideHint"_tr());

        property::separator();
        ImGui::TextDisabled("%s", "playback.refactorEditor.worldEnv.weatherLabel"_tr().c_str());
        if (keyframe::hasActiveWeatherTrack(*project)) {
            drawWrappedHint("playback.refactorEditor.worldEnv.weatherTrackActiveHint"_tr());
        }
        drawWeatherModeChips(
            "world-weather-mode",
            project->weatherOverride,
            [&](state::editing::model::WeatherOverride mode) {
                if (project->weatherOverride != mode) {
                    EditorAction action{EditorActionType::SetWeatherOverride};
                    action.kind = static_cast<int>(mode);
                    ctx.submitAction(std::move(action));
                }
            },
            theme::kTextDim
        );
        drawWrappedHint("playback.refactorEditor.worldEnv.weatherHint"_tr());
        property::endCard();
    } else {
        mDaytimeOverrideDragging = false;
    }

    ImGui::EndDisabled();
}

void DetailsPanel::drawSettingsPage(PanelContext const& ctx) {
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kTextDim;
    property::beginInspector(
        "playback.refactorEditor.inspector.settings"_tr(),
        "playback.refactorEditor.inspector.settingsSubtitle"_tr(),
        headerOpts
    );

    if (property::beginCard("##card-settings-ui-scale", "playback.refactorEditor.inspector.uiScale"_tr().c_str())) {
        struct Tier {
            UiScaleTier tier;
            std::string label;
        };
        float const       scale   = metrics::scale();
        UiScaleTier const current = ctx.commands.uiScaleTier();
        if (property::choiceChip(
                ("playback.refactorEditor.inspector.uiScaleAuto"_tr() + "##ui-scale-auto").c_str(),
                current == UiScaleTier::Auto,
                -1.0f,
                theme::kTextDim
            )) {
            ctx.commands.setUiScaleTier(UiScaleTier::Auto);
        }
        std::array const fixedTiers{
            Tier{UiScaleTier::Small,  "playback.refactorEditor.inspector.uiScaleSmall"_tr() },
            Tier{UiScaleTier::Medium, "playback.refactorEditor.inspector.uiScaleMedium"_tr()},
            Tier{UiScaleTier::Large,  "playback.refactorEditor.inspector.uiScaleLarge"_tr() },
            Tier{UiScaleTier::Huge,   "playback.refactorEditor.inspector.uiScaleHuge"_tr()  },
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
            if (property::choiceChip(entry.label.c_str(), current == entry.tier, w, theme::kTextDim)) {
                ctx.commands.setUiScaleTier(entry.tier);
            }
            ImGui::PopID();
        }
        if (current == UiScaleTier::Auto) {
            drawWrappedHint(
                "playback.refactorEditor.inspector.uiScaleAutoHint"_tr(
                    static_cast<int>(calculateReplayUIScale(current, ImGui::GetIO().DisplaySize.y) * 100.0f)
                )
            );
        }
        property::endCard();
    }

    {
        auto const& schema      = core::ui::playbackSettingsSchema();
        auto const  findSetting = [&](std::string_view id) -> core::ui::SettingDescriptor const* {
            auto const it = std::find_if(schema.begin(), schema.end(), [&](auto const& entry) {
                return entry.id == id;
            });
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
                    auto const currentPref = ctx.commands.layoutPreference();
                    ImGui::PushID("layout-pref");
                    renderChoices(
                        *layoutDesc,
                        [&](std::string_view val) { return currentPref == core::ui::layoutPreferenceFromName(val); },
                        [&](std::string_view val) {
                            ctx.commands.setLayoutPreference(core::ui::layoutPreferenceFromName(val));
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
                    auto const currentSim = ctx.commands.simulatedInputMode();
                    ImGui::PushID("sim-input");
                    renderChoices(
                        *inputDesc,
                        [&](std::string_view val) {
                            if (val == "auto") return !currentSim.has_value();
                            return currentSim == core::ui::inputModeFromName(val);
                        },
                        [&](std::string_view val) {
                            ctx.commands.setSimulatedInputMode(
                                val == "auto" ? std::nullopt : core::ui::inputModeFromName(val)
                            );
                        }
                    );
                    ImGui::PopID();
                    if (!inputDesc->descriptionKey.empty()) {
                        drawWrappedHint(playback::i18n::tr(inputDesc->descriptionKey));
                    }
                }
                std::string const activeProfileLabel =
                    (ctx.displayMetrics.resolveProfile() == core::ui::LayoutProfile::CompactTouch)
                        ? "playback.settings.ui.layoutPreference.compactTouch"_tr()
                        : "playback.settings.ui.layoutPreference.desktop"_tr();
                std::string const activeInputLabel = [&] {
                    switch (ctx.displayMetrics.activeInput) {
                    case ports::InputMode::Touch:
                        return "playback.settings.ui.simulatedInputMode.touch"_tr();
                    case ports::InputMode::Gamepad:
                        return "playback.settings.ui.simulatedInputMode.gamepad"_tr();
                    case ports::InputMode::MouseKeyboard:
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
        bool infoOverlay = ctx.commands.isInfoOverlayVisible();
        if (ImGui::Checkbox(("playback.refactorEditor.viewport.infoOverlay"_tr() + "##set-info").c_str(), &infoOverlay))
            ctx.commands.setInfoOverlayVisible(infoOverlay);
        bool autoPreview = ctx.commands.isAutoPreviewEnabled();
        if (ImGui::Checkbox(("playback.refactorEditor.viewport.autoPreview"_tr() + "##set-auto").c_str(), &autoPreview))
            ctx.commands.setAutoPreviewEnabled(autoPreview);
        bool cameraPath = ctx.commands.isCameraPathVisible();
        if (ImGui::Checkbox(("playback.refactorEditor.menu.cameraPath"_tr() + "##set-path").c_str(), &cameraPath))
            ctx.commands.toggleCameraPath();
        bool snap = ctx.commands.isSnapEnabled();
        if (ImGui::Checkbox(("playback.refactorEditor.timeline.snap"_tr() + "##set-snap").c_str(), &snap))
            ctx.commands.setSnapEnabled(snap);
        property::endCard();
    }

    if (property::beginCard(
            "##card-settings-shortcut-lens",
            "playback.refactorEditor.inspector.shortcutKeyframeLens"_tr().c_str()
        )) {
        struct LensOption {
            ShortcutKeyframeLensMode mode;
            std::string              label;
        };
        float const                    scale   = metrics::scale();
        ShortcutKeyframeLensMode const current = ctx.commands.shortcutKeyframeLensMode();
        std::array const               options{
            LensOption{
                       ShortcutKeyframeLensMode::MatchPreview,
                       "playback.refactorEditor.inspector.shortcutKeyframeLensMatchPreview"_tr()
            },
            LensOption{
                       ShortcutKeyframeLensMode::FreeCamera,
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
                ctx.commands.setShortcutKeyframeLensMode(entry.mode);
            }
            ImGui::PopID();
        }
        drawWrappedHint("playback.refactorEditor.inspector.shortcutKeyframeLensHint"_tr());
        property::endCard();
    }

    if (property::beginCard("##card-settings-aspect", "playback.refactorEditor.viewport.aspectTooltip"_tr().c_str())) {
        float const scale   = metrics::scale();
        float const current = ctx.commands.videoAspectRatio();
        float const gap     = 4.0f * scale;
        float const availW  = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        int const   cols    = availW >= 200.0f * scale ? 3 : 2;
        float const cellW   = std::max(1.0f, (availW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
        int         index   = 0;
        for (auto const& preset : widgets::kAspectPresets) {
            int const col = index % cols;
            if (col > 0) ImGui::SameLine(0.0f, gap);
            float const w = (col == cols - 1) ? -1.0f : std::floor(cellW);
            ImGui::PushID(index);
            if (property::choiceChip(preset.label, std::abs(current - preset.ratio) < 0.01f, w, theme::kTextDim)) {
                ctx.commands.setVideoAspectRatio(preset.ratio);
            }
            ImGui::PopID();
            ++index;
        }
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

        std::string const statusText = !ctx.state.replayHasServerResourcePacks
                                         ? "playback.refactorEditor.inspector.serverPacksNoneHint"_tr()
                                         : (ctx.state.loadedWithServerResourcePacksDisabled
                                                ? "playback.refactorEditor.inspector.serverPacksSkippedHint"_tr()
                                                : "playback.refactorEditor.inspector.serverPacksLoadedHint"_tr());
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
        struct Option {
            IndicatorPos pos;
            std::string  label;
        };
        float const        scale   = metrics::scale();
        IndicatorPos const current = screen::recordingIndicatorPosition();
        std::array const   options{
            Option{IndicatorPos::TopRight, "playback.recordControls.indicatorTopRight"_tr()},
            Option{IndicatorPos::TopLeft,  "playback.recordControls.indicatorTopLeft"_tr() },
            Option{IndicatorPos::Hidden,   "playback.recordControls.indicatorHidden"_tr()  },
        };
        float const gap    = 4.0f * scale;
        float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        float const cellW  = (availW - gap * 2.0f) / 3.0f;
        bool        fits3  = true;
        for (auto const& entry : options) {
            if (ImGui::CalcTextSize(entry.label.c_str()).x + 12.0f * scale > cellW) {
                fits3 = false;
                break;
            }
        }
        for (size_t i = 0; i < options.size(); ++i) {
            auto const& entry = options[i];
            if (fits3 && i > 0) ImGui::SameLine(0.0f, gap);
            float const w = !fits3 ? -1.0f : (i == options.size() - 1 ? -1.0f : std::floor(cellW));
            ImGui::PushID(static_cast<int>(entry.pos));
            if (property::choiceChip(entry.label.c_str(), current == entry.pos, w, theme::kTextDim)) {
                screen::setRecordingIndicatorPosition(entry.pos);
                playback::state::saveRecordingIndicatorPreference(entry.pos);
            }
            ImGui::PopID();
        }
        drawWrappedHint("playback.recordControls.indicatorPositionHint"_tr());
        property::endCard();
    }
}

} // namespace playback::editor::ui
