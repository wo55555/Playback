#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <ranges>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;

namespace timeline_detail {

namespace {

using widgets::formatTick;

int utf8CharLength(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

std::optional<unsigned int> decodeUtf8First(char const* text) {
    if (!text || *text == '\0') return std::nullopt;
    auto const* bytes = reinterpret_cast<unsigned char const*>(text);
    if (bytes[0] < 0x80) return bytes[0];
    if ((bytes[0] & 0xE0) == 0xC0 && (bytes[1] & 0xC0) == 0x80) {
        return static_cast<unsigned int>((bytes[0] & 0x1F) << 6 | (bytes[1] & 0x3F));
    }
    if ((bytes[0] & 0xF0) == 0xE0 && (bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80) {
        return static_cast<unsigned int>((bytes[0] & 0x0F) << 12 | (bytes[1] & 0x3F) << 6 | (bytes[2] & 0x3F));
    }
    if ((bytes[0] & 0xF8) == 0xF0 && (bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80
        && (bytes[3] & 0xC0) == 0x80) {
        return static_cast<unsigned int>(
            (bytes[0] & 0x07) << 18 | (bytes[1] & 0x3F) << 12 | (bytes[2] & 0x3F) << 6 | (bytes[3] & 0x3F)
        );
    }
    return std::nullopt;
}

} // namespace

PlayheadBadgeMetrics computePlayheadBadge(
    float                canvasLeft,
    float                canvasRight,
    float                rulerTop,
    float                headerHeight,
    TimelineScale const& scale,
    int                  displayTick,
    bool                 markerHere
) {
    float const          uiScale = metrics::scale();
    PlayheadBadgeMetrics out;
    out.playheadX = std::clamp(scale.xAt(static_cast<float>(displayTick)), canvasLeft, canvasRight);
    out.text      = formatTick(displayTick);
    out.fontSize  = std::max(10.5f, std::round(metrics::font() * 0.76f));
    out.textSize  = ImGui::GetFont()->CalcTextSizeA(out.fontSize, FLT_MAX, 0.0f, out.text.c_str());
    // A marker at the playhead sits under the badge, so the badge shows a small flag for it before the time.
    out.markerW   = markerHere ? std::round(6.0f * uiScale) : 0.0f;
    out.markerGap = markerHere ? std::round(3.0f * uiScale) : 0.0f;
    out.badgeW    = out.textSize.x + out.markerW + out.markerGap + 9.0f * uiScale;
    out.badgeH    = std::max(14.5f, headerHeight - 6.0f * uiScale);
    out.badgeX    = std::clamp(out.playheadX - out.badgeW * 0.5f, canvasLeft, canvasRight - out.badgeW);
    out.badgeY    = rulerTop + 1.5f * uiScale;
    return out;
}

bool contains(ImVec2 const& minimum, ImVec2 const& maximum, ImVec2 const& point) {
    return point.x >= minimum.x && point.x <= maximum.x && point.y >= minimum.y && point.y <= maximum.y;
}

std::pair<int, int> clipBoundsOnCamera(
    state::editing::model::CameraEntity const& camera,
    state::editing::model::Clip const&         clip,
    int                                        totalTicks
) {
    int minIn  = 0;
    int maxOut = totalTicks;
    for (auto const& other : camera.clips) {
        if (other.id == clip.id) continue;
        if (other.outTick <= clip.inTick) minIn = std::max(minIn, other.outTick);
        if (other.inTick >= clip.outTick) maxOut = std::min(maxOut, other.inTick);
    }
    minIn  = std::clamp(minIn, 0, totalTicks);
    maxOut = std::clamp(maxOut, minIn, totalTicks);
    return {minIn, maxOut};
}

std::string elideTextToWidth(ImFont* font, float fontSize, std::string_view text, float maxWidth) {
    if (text.empty() || maxWidth <= 0.0f) return {};
    float const fullWidth = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x;
    if (fullWidth <= maxWidth) return std::string{text};

    constexpr char const* kEllipsis = "...";
    float const           dotsWidth = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, kEllipsis).x;
    if (dotsWidth > maxWidth) return {};

    size_t bestEnd = 0;
    size_t pos     = 0;
    while (pos < text.size()) {
        int const    step = utf8CharLength(static_cast<unsigned char>(text[pos]));
        size_t const next = std::min(text.size(), pos + static_cast<size_t>(step));
        float const width = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.data(), text.data() + next).x + dotsWidth;
        if (width > maxWidth) break;
        bestEnd = next;
        pos     = next;
    }
    std::string result{text.substr(0, bestEnd)};
    result += kEllipsis;
    return result;
}

void drawCompactIconAtCentre(
    ImDrawList*   drawList,
    char const*   icon,
    ImVec2 const& centre,
    float         glyphSize,
    ImU32         color
) {
    ImFont*            font  = ImGui::GetFont();
    ImFontGlyph const* glyph = nullptr;
    if (auto const codepoint = decodeUtf8First(icon)) {
        if (ImFontBaked* baked = font->GetFontBaked(glyphSize)) {
            glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint));
        }
    }
    if (!glyph) {
        ImVec2 const fallback = font->CalcTextSizeA(glyphSize, FLT_MAX, 0.0f, icon);
        drawList->AddText(
            font,
            glyphSize,
            {std::floor(centre.x - fallback.x * 0.5f + 0.5f), std::floor(centre.y - fallback.y * 0.5f + 0.5f)},
            color,
            icon
        );
        return;
    }
    ImVec2 const pos{
        std::floor(centre.x - (glyph->X0 + glyph->X1) * 0.5f + 0.5f),
        std::floor(centre.y - (glyph->Y0 + glyph->Y1) * 0.5f + 0.5f)
    };
    drawList->AddText(font, glyphSize, pos, color, icon);
}

bool defaultFreezeStateAt(state::editing::model::FreezeTrack const& track, int tick) {
    auto const it = track.keysByTick.lower_bound(tick);
    if (it == track.keysByTick.begin()) return true;
    return !std::prev(it)->second.frozen;
}

char const* weatherModeIcon(state::editing::model::WeatherOverride mode) {
    using Weather = state::editing::model::WeatherOverride;
    switch (mode) {
    case Weather::Recorded:
        return ICON_WORLD;
    case Weather::Clear:
        return ICON_WEATHER_CLEAR;
    case Weather::Overcast:
        return ICON_WEATHER_OVERCAST;
    case Weather::Rain:
        return ICON_WEATHER_RAIN;
    case Weather::Snow:
        return ICON_WEATHER_SNOW;
    case Weather::Thunder:
        return ICON_WEATHER_THUNDER;
    }
    return ICON_WEATHER;
}

std::string weatherModeLabel(state::editing::model::WeatherOverride mode) {
    using Weather = state::editing::model::WeatherOverride;
    switch (mode) {
    case Weather::Recorded:
        return "playback.refactorEditor.worldEnv.weatherRecorded"_tr();
    case Weather::Clear:
        return "playback.refactorEditor.worldEnv.weatherClear"_tr();
    case Weather::Overcast:
        return "playback.refactorEditor.worldEnv.weatherOvercast"_tr();
    case Weather::Rain:
        return "playback.refactorEditor.worldEnv.weatherRain"_tr();
    case Weather::Snow:
        return "playback.refactorEditor.worldEnv.weatherSnow"_tr();
    case Weather::Thunder:
        return "playback.refactorEditor.worldEnv.weatherThunder"_tr();
    }
    return "playback.refactorEditor.worldEnv.weatherRecorded"_tr();
}

std::vector<state::editing::model::KeyframeRef> selectedKeyframeRefs(PanelContext const& ctx) {
    std::vector<state::editing::model::KeyframeRef> refs;
    refs.reserve(ctx.selection.keyframeCount());
    for (auto const& key : ctx.selection.keyframes()) refs.push_back({key.trackId, key.tick, std::nullopt});
    return refs;
}

void drawKeyframeDiamond(ImDrawList* drawList, float x, float centerY, float radius, ImU32 fill, ImU32 outline) {
    ImVec2 const top{x, centerY - radius};
    ImVec2 const right{x + radius, centerY};
    ImVec2 const bottom{x, centerY + radius};
    ImVec2 const left{x - radius, centerY};
    drawList->AddQuadFilled(top, right, bottom, left, fill);
    drawList->AddQuad(top, right, bottom, left, outline, 1.5f);
}

void drawKeyframeSquare(ImDrawList* drawList, float x, float centerY, float radius, ImU32 fill, ImU32 outline) {
    float const h = radius * 0.8f;
    drawList->AddRectFilled({x - h, centerY - h}, {x + h, centerY + h}, fill);
    drawList->AddRect({x - h, centerY - h}, {x + h, centerY + h}, outline, 0.0f, 0, 1.5f);
}

void drawKeyframeCircle(
    ImDrawList* drawList,
    float       x,
    float       centerY,
    float       radius,
    ImU32       fill,
    ImU32       outline,
    bool        thirdPerson,
    bool        thirdPersonCustom,
    bool        hold
) {
    float const r     = radius * 0.92f;
    int const   alpha = static_cast<int>((fill >> IM_COL32_A_SHIFT) & 0xff);
    drawList->AddCircleFilled({x, centerY}, r, fill);
    drawList->AddCircle({x, centerY}, r, outline, 0, 1.5f);
    if (thirdPerson) {
        drawList->AddCircleFilled({x, centerY}, r * 0.58f, IM_COL32(0x16, 0x18, 0x20, alpha));
        if (thirdPersonCustom) {
            ImU32 const core = IM_COL32(0xf4, 0xf8, 0xff, alpha);
            if (hold) {
                float const h = std::max(1.25f, r * 0.34f);
                drawList->AddRectFilled({x - h, centerY - h}, {x + h, centerY + h}, core);
            } else {
                float const d = std::max(1.5f, r * 0.46f);
                drawList->AddQuadFilled({x, centerY - d}, {x + d, centerY}, {x, centerY + d}, {x - d, centerY}, core);
            }
        } else {
            drawList->AddCircleFilled({x, centerY}, std::max(1.1f, r * 0.24f), fill);
        }
    } else {
        drawList->AddCircleFilled({x, centerY}, std::max(1.25f, r * 0.30f), IM_COL32(0xf4, 0xf8, 0xff, alpha));
    }
}

void drawDiagonalHatch(
    ImDrawList*   drawList,
    ImVec2 const& min,
    ImVec2 const& max,
    ImU32         color,
    float         spacing,
    float         thickness
) {
    if (max.x <= min.x || max.y <= min.y || spacing <= 1.0f) return;
    float const height = max.y - min.y;
    drawList->PushClipRect(min, max, true);
    for (float x = min.x - height; x < max.x; x += spacing) {
        drawList->AddLine({x, max.y}, {x + height, min.y}, color, thickness);
    }
    drawList->PopClipRect();
}

void drawDashedHorizontalLine(
    ImDrawList* drawList,
    float       x0,
    float       x1,
    float       y,
    ImU32       color,
    float       dashLen,
    float       gapLen,
    float       thickness
) {
    if (x1 <= x0 || dashLen <= 0.0f) return;
    float const step = dashLen + std::max(0.0f, gapLen);
    for (float x = x0; x < x1; x += step) {
        float const segEnd = std::min(x1, x + dashLen);
        drawList->AddLine({x, y}, {segEnd, y}, color, thickness);
    }
}

} // namespace timeline_detail

using namespace timeline_detail;

namespace {
constexpr float kBoxDragThreshold = 4.0f;
} // namespace

int TimelinePanel::snapTick(int tick, int totalTicks) const {
    tick = std::clamp(tick, 0, totalTicks);
    if (!mSnapEnabled) return tick;
    constexpr float GridTicks = static_cast<float>(kTicksPerSecond);
    return std::clamp(static_cast<int>(std::round(static_cast<float>(tick) / GridTicks) * GridTicks), 0, totalTicks);
}

void TimelinePanel::draw(PanelContext const& ctx, bool allowInput) {
    draw(ctx, allowInput, DisplayOptions{});
}

void TimelinePanel::draw(PanelContext const& ctx, bool allowInput, DisplayOptions const& options) {
    std::optional<PendingAudioPick::Result> pendingAudioPick;
    {
        std::lock_guard lock(mPendingAudioPick->mutex);
        pendingAudioPick = std::move(mPendingAudioPick->result);
        mPendingAudioPick->result.reset();
    }
    auto const& state   = ctx.state;
    auto const  project = state.project;
    if (!project) {
        widgets::noActiveProjectPlaceholder();
        return;
    }
    if (pendingAudioPick) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, pendingAudioPick->trackId);
        if (track && !track->locked) {
            std::string const clipId = state::editing::ClipOps::nextAudioClipId(*project);
            EditorAction      action{EditorActionType::AddAudioClip};
            action.id   = pendingAudioPick->trackId;
            action.path = std::move(pendingAudioPick->path);
            action.tick = std::clamp(pendingAudioPick->tick, 0, std::max(0, state.totalTicks));
            ctx.submitAction(std::move(action));
            queueAudioClipSelection(pendingAudioPick->trackId, clipId);
        }
    }

    if (!allowInput) {
        mRulerDragTick    = -1;
        mDraggingPlayhead = false;
        mDraggingKeyframeCameraId.clear();
        mDraggingKeyframeStartTick       = -1;
        mDraggingKeyframeMoved           = false;
        mDraggingSpeedKeyframeOriginTick = -1;
        mDraggingSpeedKeyframeTick       = -1;
        mDraggingSpeedKeyframeMoved      = false;
        mDraggingFreezeKeyframeOriginTick = -1;
        mDraggingFreezeKeyframeTick       = -1;
        mDraggingFreezeKeyframeMoved      = false;
        mDraggingTimelapseKeyframeOriginTick = -1;
        mDraggingTimelapseKeyframeTick       = -1;
        mDraggingTimelapseKeyframeMoved      = false;
        mDraggingTimeOfDayKeyframeOriginTick = -1;
        mDraggingTimeOfDayKeyframeTick       = -1;
        mDraggingTimeOfDayKeyframeMoved      = false;
        mTimeOfDayGroupDrag                  = false;
        mTimeOfDayGroupDragDelta             = 0;
        mDraggingWeatherKeyframeOriginTick   = -1;
        mDraggingWeatherKeyframeTick         = -1;
        mDraggingWeatherKeyframeMoved        = false;
        mWeatherGroupDrag                    = false;
        mWeatherGroupDragDelta               = 0;
        mDraggingAudioTrackId.clear();
        mDraggingAudioClipId.clear();
        mDraggingAudioOriginTick   = -1;
        mDraggingAudioDraftTick    = -1;
        mDraggingAudioMoved        = false;
        mRangeDragMode             = 0;
        mDraggingOverviewWindow    = false;
        mExportMarkerDrag          = 0;
        mExportDragInTick          = -1;
        mExportDragOutTick         = -1;
        mGroupDrag                 = false;
        mGroupDragDelta            = 0;
        mBoxPending                = false;
        mBoxSelecting              = false;
        mBoxClickTimeOfDay         = false;
        mBoxClickWeather           = false;
        mPenPendingAdd             = false;
        mPenPendingTimeOfDay       = false;
        mPenPendingWeather         = false;
        mPenPendingTick            = -1;
        mBoxClickCameraId.clear();
        mBoxClickClipId.clear();
        mBoxClickKeyTick = -1;
        mMarkerDragId.clear();
        mMarkerDragMoved = false;
        mClipDragMode    = 0;
        mClipDragCameraId.clear();
        mClipDragId.clear();
        mClipDragMoved = false;
    }
    if (mLastActiveSceneId != project->activeSceneId) {
        mLastActiveSceneId = project->activeSceneId;
        mScrollY           = 0.0f;
        mDraggingKeyframeCameraId.clear();
        mDraggingKeyframeStartTick       = -1;
        mDraggingKeyframeMoved           = false;
        mDraggingSpeedKeyframeOriginTick = -1;
        mDraggingSpeedKeyframeTick       = -1;
        mDraggingSpeedKeyframeMoved      = false;
        mDraggingFreezeKeyframeOriginTick = -1;
        mDraggingFreezeKeyframeTick       = -1;
        mDraggingFreezeKeyframeMoved      = false;
        mDraggingTimelapseKeyframeOriginTick = -1;
        mDraggingTimelapseKeyframeTick       = -1;
        mDraggingTimelapseKeyframeMoved      = false;
        mDraggingTimeOfDayKeyframeOriginTick = -1;
        mDraggingTimeOfDayKeyframeTick       = -1;
        mDraggingTimeOfDayKeyframeMoved      = false;
        mTimeOfDayGroupDrag                  = false;
        mTimeOfDayGroupDragDelta             = 0;
        mDraggingWeatherKeyframeOriginTick   = -1;
        mDraggingWeatherKeyframeTick         = -1;
        mDraggingWeatherKeyframeMoved        = false;
        mWeatherGroupDrag                    = false;
        mWeatherGroupDragDelta               = 0;
        mDraggingAudioTrackId.clear();
        mDraggingAudioClipId.clear();
        mDraggingAudioOriginTick   = -1;
        mDraggingAudioDraftTick    = -1;
        mDraggingAudioMoved        = false;
        mGroupDrag                 = false;
        mGroupDragDelta            = 0;
        mBoxPending                = false;
        mBoxSelecting              = false;
        mBoxClickTimeOfDay         = false;
        mBoxClickWeather           = false;
        mPenPendingAdd             = false;
        mPenPendingTimeOfDay       = false;
        mPenPendingWeather         = false;
        mPenPendingTick            = -1;
        mBoxClickCameraId.clear();
        mBoxClickClipId.clear();
        mBoxClickKeyTick = -1;
        mTrackDragCameraId.clear();
        mClipDragMode = 0;
        mClipDragCameraId.clear();
        mClipDragId.clear();
        mClipDragMoved     = false;
        mExportMarkerDrag       = 0;
        mExportDragInTick       = -1;
        mExportDragOutTick      = -1;
        mDraggingOverviewWindow = false;
    }
    mSnapGuideTick = -1;
    applyPendingSelection(ctx);

    mAnimator.beginFrame();
    mTrackTree.setSearch(options.compactSheetMode ? std::string_view{} : std::string_view{mTrackSearch});
    mTrackTree.rebuild(*project);
    int displayTick = mPendingSeekTick >= 0 ? mPendingSeekTick : state.currentTick;
    if (mRulerDragTick >= 0) displayTick = mRulerDragTick;

    ImVec2 const fullMin   = ImGui::GetCursorScreenPos();
    ImVec2 const available = ImGui::GetContentRegionAvail();
    float const  minHeight = options.compactSheetMode ? 100.0f : 140.0f;
    if (available.x < 220.0f || available.y < minHeight) return;

    float const uiScale     = metrics::scale();
    float const dp          = std::max(0.5f, ctx.tokens.dpiScale);
    bool const  touch       = ctx.tokens.isTouch();
    bool const  medium      = ctx.tokens.layoutClass == core::ui::LayoutClass::Medium;
    float const touchMinHit = touch ? std::clamp(ctx.tokens.minHitSizePx, 36.0f * uiScale, 44.0f * uiScale) : 0.0f;
    float const touchRowH   = touch ? std::clamp(ctx.tokens.minHitSizePx * 0.78f, 30.0f * uiScale, 36.0f * uiScale) : 0.0f;
    float const touchBarH   = touch ? std::clamp(ctx.tokens.minHitSizePx * 0.58f, 22.0f * uiScale, 28.0f * uiScale) : 0.0f;

    Layout layout;
    layout.fullMin          = fullMin;
    layout.fullMax          = {fullMin.x + available.x, fullMin.y + available.y};
    layout.compactSheetMode = options.compactSheetMode;
    if (options.compactSheetMode) {
        layout.toolbarFit  = {};
        layout.titleBottom = fullMin.y;
    } else if (ctx.tokens.isCompact()) {
        float const compactTitleH =
            touch ? std::max(metrics::controlRow(), std::round(touchMinHit) + 2.0f * uiScale) : metrics::controlRow();
        layout.toolbarFit  = {};
        layout.titleBottom = fullMin.y + compactTitleH;
    } else {
        float const titleRowH =
            (medium && !touch) ? std::max(metrics::control() + 2.0f * uiScale, metrics::controlRow() - 2.0f * uiScale)
                               : metrics::controlRow();
        layout.toolbarFit  = timeline_toolbar::fit(available.x, toolbarWidths(ctx));
        layout.titleBottom = fullMin.y + titleRowH * static_cast<float>(layout.toolbarFit.rows);
    }
    float const sceneTabH = options.compactSheetMode
                              ? std::max(metrics::sceneTabRow(), std::round(32.0f * dp))
                              : (touch ? std::max(metrics::sceneTabRow(), std::round(touchRowH * 0.92f))
                                       : metrics::sceneTabRow());
    float const rangeBarH = touch ? std::max(metrics::rangeBar(), std::round(touchBarH)) : metrics::rangeBar();
    layout.sceneTabBottom = layout.titleBottom + sceneTabH;
    bool const showOverview =
        options.showOverviewMinimap && !options.compactSheetMode && state.totalTicks > 0 && available.y >= 150.0f * uiScale;
    layout.overviewTop    = layout.sceneTabBottom;
    layout.overviewHeight = showOverview ? std::clamp(std::round(18.0f * uiScale), 16.0f, 28.0f) : 0.0f;
    layout.rulerTop       = layout.overviewTop + layout.overviewHeight;
    layout.headerHeight   = touch ? std::max(metrics::ruler(), std::round(touchRowH)) : metrics::ruler();
    layout.bodyTop        = layout.rulerTop + layout.headerHeight;
    layout.camerasTop     = layout.bodyTop;
    layout.bodyBottom     = layout.fullMax.y - rangeBarH;

    float const toolStripW = options.compactSheetMode
                               ? 0.0f
                               : (touch ? std::max(metrics::rail(), std::round(touchMinHit) + 2.0f * uiScale)
                                        : metrics::rail());
    layout.toolStripRight = fullMin.x + toolStripW;
    layout.listLeft       = layout.toolStripRight;
    float const fontSize  = ImGui::GetFontSize();
    if (options.compactSheetMode) {
        float const minSheetListW = std::round(108.0f * dp);
        float const maxSheetListW = std::max(minSheetListW, std::min(std::round(150.0f * dp), available.x * 0.45f));
        layout.listWidth          = std::clamp(std::round(available.x * 0.19f), minSheetListW, maxSheetListW);
    } else {
        float const minimumListWidth =
            touch ? std::max({fontSize * 8.5f, 140.0f * uiScale, std::round(176.0f * uiScale)})
                  : (medium ? std::max(fontSize * 7.5f, 124.0f * uiScale) : std::max(fontSize * 8.5f, 140.0f * uiScale));
        float const maxListWidth =
            std::max(minimumListWidth, available.x - toolStripW - std::max(fontSize * 12.0f, 180.0f * uiScale));
        layout.listWidth = std::clamp(available.x * mTrackListWidthRatio, minimumListWidth, maxListWidth);
    }
    float const splitterW = options.compactSheetMode ? std::max(2.0f, std::round(2.0f * dp)) : metrics::splitter();
    layout.canvasLeft     = layout.listLeft + layout.listWidth + splitterW;
    layout.canvasWidth    = std::max(1.0f, layout.fullMax.x - layout.canvasLeft);

    auto* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(fullMin, layout.fullMax, theme::kTimelineBg);

    if (!options.compactSheetMode) {
        drawTitleRow(ctx, layout, displayTick);
    }
    drawSceneTabs(ctx, layout, allowInput);
    if (!options.compactSheetMode) {
        drawToolStrip(ctx, layout, allowInput);
    }

    float const fitPixelsPerTick = layout.canvasWidth / static_cast<float>(std::max(1, state.totalTicks));
    float       pixelsPerTick    = fitPixelsPerTick * mZoomScale;
    float       maxScroll        = std::max(0.0f, state.totalTicks * pixelsPerTick - layout.canvasWidth);
    mScrollX                     = std::clamp(mScrollX, 0.0f, maxScroll);

    if (layout.overviewHeight > 0.0f) {
        drawOverviewMinimap(ctx, layout, displayTick, allowInput);
        if (mPendingSeekTick >= 0 && mRulerDragTick < 0) displayTick = mPendingSeekTick;
        pixelsPerTick = fitPixelsPerTick * mZoomScale;
        maxScroll     = std::max(0.0f, state.totalTicks * pixelsPerTick - layout.canvasWidth);
        mScrollX      = std::clamp(mScrollX, 0.0f, maxScroll);
    } else {
        mDraggingOverviewWindow = false;
    }

    TimelineScale const scale{layout.canvasLeft, layout.canvasWidth, pixelsPerTick, mScrollX, state.totalTicks};

    float trackContentHeight = 0.0f;
    for (auto const& row : mTrackTree.rows()) trackContentHeight += row.height;
    float const visibleTrackHeight = std::max(0.0f, layout.bodyBottom - layout.camerasTop);
    float const maxScrollY         = std::max(0.0f, trackContentHeight - visibleTrackHeight);
    mScrollY                       = std::clamp(mScrollY, 0.0f, maxScrollY);

    // The band is the gap between the track list and the canvas; the child windows on either side would take its hover.
    ImVec2 const listSplitterMin{layout.listLeft + layout.listWidth, layout.rulerTop};
    ImVec2 const listSplitterMax{layout.canvasLeft, layout.bodyBottom};
    bool         listSplitterHovered = false;
    bool         listSplitterActive  = false;
    if (!options.compactSheetMode) {
        ImGui::SetCursorScreenPos(listSplitterMin);
        ImGui::InvisibleButton(
            "##timeline-list-splitter",
            {listSplitterMax.x - listSplitterMin.x, listSplitterMax.y - listSplitterMin.y}
        );
        listSplitterHovered = ImGui::IsItemHovered();
        listSplitterActive  = ImGui::IsItemActive();
        if (listSplitterHovered || listSplitterActive) {
            ImGui::SetMouseCursor(listSplitterActive ? theme::kCursorGrabbing : theme::kCursorGrab);
        }
        if (allowInput && listSplitterActive && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            float const listRight = ImGui::GetMousePos().x - metrics::splitter() * 0.5f;
            mTrackListWidthRatio  = std::clamp((listRight - layout.listLeft) / available.x, 0.15f, 0.50f);
        }
    }

    drawTrackHeaders(ctx, layout, allowInput);
    if (listSplitterHovered || listSplitterActive) {
        drawList->AddRectFilled(
            listSplitterMin,
            listSplitterMax,
            listSplitterActive ? theme::kAccent : theme::withAlpha(theme::kAccent, 0xa0)
        );
    }

    drawList
        ->AddRectFilled({layout.canvasLeft, layout.bodyTop}, {layout.fullMax.x, layout.bodyBottom}, theme::kTimelineBg);
    drawList->PushClipRect({layout.canvasLeft, layout.rulerTop}, {layout.fullMax.x, layout.bodyBottom}, true);
    drawRuler(ctx, layout, scale, displayTick);

    ImGui::SetCursorScreenPos({layout.canvasLeft, layout.rulerTop});
    ImGui::InvisibleButton("##timeline-ruler", {layout.canvasWidth, layout.bodyTop - layout.rulerTop});
    // A marker pin under the cursor takes the press, so markers can be dragged without scrubbing.
    std::string const hoveredMarker =
        ImGui::IsItemHovered() ? markerAt(ctx, layout, scale, ImGui::GetMousePos()) : std::string{};
    if (allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        if (!hoveredMarker.empty()) {
            auto const marker = std::ranges::find(project->markers, hoveredMarker, &state::editing::model::Marker::id);
            ctx.selection.select(state::editing::model::SelectedMarker{hoveredMarker});
            ctx.commands.showSelectionInspector();
            mMarkerMenuId   = hoveredMarker;
            mMarkerRenameId.clear();
            float const x = scale.xAt(static_cast<float>(marker->tick));
            widgets::openAnchoredPopup("##timeline-marker-menu", {x, layout.rulerTop}, {x, layout.bodyTop});
        } else {
            mRulerMenuTick = std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks);
            ImVec2 const anchor{scale.xAt(static_cast<float>(mRulerMenuTick)), layout.rulerTop};
            widgets::openAnchoredPopup("##timeline-ruler-menu", anchor, {anchor.x, layout.bodyTop});
        }
    }
    if (allowInput && ImGui::IsItemClicked(ImGuiMouseButton_Left) && !hoveredMarker.empty()) {
        auto const marker = std::ranges::find(project->markers, hoveredMarker, &state::editing::model::Marker::id);
        ctx.selection.select(state::editing::model::SelectedMarker{hoveredMarker});
        ctx.commands.showSelectionInspector();
        mMarkerDragId     = hoveredMarker;
        mMarkerDragStartX = ImGui::GetMousePos().x;
        mMarkerDragTick   = marker->tick;
        mMarkerDragMoved  = false;
    }
    if (!hoveredMarker.empty() || !mMarkerDragId.empty()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (allowInput && mMarkerDragId.empty() && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        mRulerDragTick = std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks);
        if (ImGui::GetIO().KeyShift) {
            mRulerDragTick = snapToEditPoints(ctx, mRulerDragTick, scale.pixelsPerTick, false, true, {}, {});
        }
        displayTick = mRulerDragTick;
    }
    if (allowInput && ImGui::IsItemDeactivated()) {
        if (mRulerDragTick >= 0) submitSeek(ctx, mRulerDragTick);
        mRulerDragTick = -1;
    }
    if (allowInput && !mMarkerDragId.empty()) {
        auto const marker = std::ranges::find(project->markers, mMarkerDragId, &state::editing::model::Marker::id);
        if (marker == project->markers.end()) {
            mMarkerDragId.clear();
        } else {
            if (std::abs(ImGui::GetMousePos().x - mMarkerDragStartX) >= 2.0f) mMarkerDragMoved = true;
            if (mMarkerDragMoved) {
                int tick = std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks);
                if (ImGui::GetIO().KeyShift) {
                    tick = snapToEditPoints(ctx, tick, scale.pixelsPerTick, true, true, {}, mMarkerDragId);
                }
                // Never land on another marker's tick; the command would reject it anyway.
                if (std::ranges::any_of(project->markers, [&](auto const& other) {
                        return other.id != mMarkerDragId && other.tick == tick;
                    })) {
                    tick = mMarkerDragTick;
                }
                mMarkerDragTick = tick;
            }
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (!mMarkerDragMoved) {
                    submitSeek(ctx, marker->tick);
                } else if (mMarkerDragTick != marker->tick) {
                    EditorAction action{EditorActionType::MoveMarker};
                    action.id   = mMarkerDragId;
                    action.tick = mMarkerDragTick;
                    ctx.submitAction(std::move(action));
                }
                mMarkerDragId.clear();
                mMarkerDragMoved = false;
            }
        }
    }

    // Box select only engages once the press has travelled a few pixels, so plain clicks still seek.
    if (allowInput && mBoxPending && !mBoxSelecting) {
        ImVec2 const now = ImGui::GetMousePos();
        if (std::abs(now.x - mBoxStart.x) + std::abs(now.y - mBoxStart.y) >= kBoxDragThreshold * metrics::scale()) {
            mBoxSelecting  = true;
            mPenPendingAdd = false;
        }
    }
    ImVec2 const boxMouse = ImGui::GetMousePos();
    ImVec2 const boxMin{std::min(mBoxStart.x, boxMouse.x), std::min(mBoxStart.y, boxMouse.y)};
    ImVec2 const boxMax{std::max(mBoxStart.x, boxMouse.x), std::max(mBoxStart.y, boxMouse.y)};

    float const keyRadius    = metrics::keyframeRadius();
    float const keyHitRadius = std::max(keyRadius, ctx.tokens.keyframeHitRadiusPx);
    float const keyHitExtra  = ctx.tokens.isTouch() ? std::max(0.0f, ctx.tokens.keyframeHitRadiusPx - keyRadius) : 0.0f;

    std::optional<keyframe::SpeedTimeMapping> audioTimeMapping;
    if (!project->audioTracks.empty()
        && (keyframe::hasActiveSpeedCurve(*project) || keyframe::hasActiveTimelapseTrack(*project))) {
        audioTimeMapping.emplace(*project);
    }

    DrawPass pass{
        .ctx              = ctx,
        .layout           = layout,
        .scale            = scale,
        .drawList         = drawList,
        .allowInput       = allowInput,
        .uiScale          = uiScale,
        .mouse            = ImGui::GetMousePos(),
        .shiftSnap        = ImGui::GetIO().KeyShift,
        .keyRadius        = keyRadius,
        .keyHitRadius     = keyHitRadius,
        .keyHitExtra      = keyHitExtra,
        .boxMin           = boxMin,
        .boxMax           = boxMax,
        .displayTick      = displayTick,
        .clickConsumed    = false,
        .selectedClip     = ctx.selection.getAs<state::editing::model::SelectedClip>(),
        .audioTimeMapping = audioTimeMapping ? &*audioTimeMapping : nullptr,
    };

    drawList->PushClipRect({layout.canvasLeft, layout.camerasTop}, {layout.fullMax.x, layout.bodyBottom}, true);
    float y         = layout.camerasTop - mScrollY;
    int   bandIndex = 0;
    // Alternating bands continue past the last track so the empty area still reads as timeline lanes.
    {
        float const bandHeight = metrics::cameraRow();
        int         band       = 0;
        for (float bandY = layout.camerasTop - mScrollY; bandY < layout.bodyBottom; bandY += bandHeight, ++band) {
            if (bandY + bandHeight < layout.camerasTop) continue;
            if (band % 2 != 0) {
                drawList->AddRectFilled(
                    {layout.canvasLeft, std::max(bandY, layout.camerasTop)},
                    {layout.fullMax.x, std::min(bandY + bandHeight, layout.bodyBottom)},
                    theme::kTimelineTrackBg
                );
            }
            if (bandY + bandHeight < layout.bodyBottom) {
                drawList->AddLine(
                    {layout.canvasLeft, bandY + bandHeight},
                    {layout.fullMax.x, bandY + bandHeight},
                    IM_COL32(0x22, 0x22, 0x26, 0xff)
                );
            }
        }
    }
    for (auto const& row : mTrackTree.rows()) {
        float const rowBottom = y + row.height;
        if (rowBottom < layout.camerasTop || y > layout.bodyBottom) {
            y = rowBottom;
            ++bandIndex;
            continue;
        }
        float const vPad      = std::max(2.5f, std::round(3.0f * uiScale));
        float const blockTop  = y + vPad;
        float const blockBot  = rowBottom - vPad;
        float const speedTabH = std::max(10.5f, std::round(11.0f * uiScale));
        RowMetrics const rowMetrics{
            .rowTop         = y,
            .rowBottom      = rowBottom,
            .blockTop       = blockTop,
            .blockBot       = blockBot,
            .keyCenterY     = std::round(blockTop + (blockBot - blockTop) * 0.515f),
            .cornerFontSize = std::max(9.0f, std::round(metrics::font() * 0.58f)),
            .cornerH        = speedTabH,
            .cornerCenterY  = blockTop + speedTabH * 0.5f,
            .eyeIconSize    = std::max(9.0f, std::round(metrics::font() * 0.64f)),
            .belowFontSize  = std::max(8.5f, std::round(metrics::font() * 0.54f)),
        };

        // Rows carry their own band so real tracks stay distinct from the filler bands underneath.
        drawList->AddRectFilled(
            {layout.canvasLeft, std::max(y, layout.camerasTop)},
            {layout.fullMax.x, std::min(rowBottom, layout.bodyBottom)},
            bandIndex % 2 == 0 ? theme::kTimelineBg : theme::kTimelineTrackBg
        );
        drawList
            ->AddLine({layout.canvasLeft, rowBottom}, {layout.fullMax.x, rowBottom}, IM_COL32(0x22, 0x22, 0x26, 0xff));
        ++bandIndex;

        switch (row.kind) {
        case TrackRowKind::Speed:
            drawSpeedTrackRow(pass, rowMetrics);
            break;
        case TrackRowKind::Freeze:
            drawFreezeTrackRow(pass, rowMetrics);
            break;
        case TrackRowKind::Timelapse:
            drawTimelapseTrackRow(pass, rowMetrics);
            break;
        case TrackRowKind::TimeOfDay:
            drawTimeOfDayTrackRow(pass, rowMetrics);
            break;
        case TrackRowKind::Weather:
            drawWeatherTrackRow(pass, rowMetrics);
            break;
        case TrackRowKind::Audio:
            drawAudioTrackRow(pass, row, rowMetrics);
            break;
        case TrackRowKind::Camera:
            drawCameraTrackRow(pass, row, rowMetrics);
            break;
        }
        y = rowBottom;
    }
    if (state.totalTicks > 0 && layout.bodyBottom > layout.camerasTop) {
        std::vector<std::pair<int, int>> activeIntervals;
        for (auto const& camera : project->cameras) {
            if (!camera.enabled) continue;
            for (auto const& clip : camera.clips) {
                if (!clip.exportEnabled) continue;
                bool const draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                int const  cIn          = std::clamp(draggingThis ? mClipDragInTick : clip.inTick, 0, state.totalTicks);
                int const  cOut = std::clamp(draggingThis ? mClipDragOutTick : clip.outTick, cIn, state.totalTicks);
                if (cIn < cOut) activeIntervals.emplace_back(cIn, cOut);
            }
        }
        std::ranges::sort(activeIntervals);

        ImU32 const overlayColor = IM_COL32(0, 0, 0, 0x18);
        auto const  shadeDim     = [&](int startTick, int endTick) {
            if (endTick <= startTick) return;
            float const x0 = std::max(layout.canvasLeft, scale.xAt(static_cast<float>(startTick)));
            float const x1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(endTick)));
            if (x1 > x0) {
                drawList->AddRectFilled({x0, layout.camerasTop}, {x1, layout.bodyBottom}, overlayColor);
            }
        };
        int cursor = 0;
        for (auto const& [cIn, cOut] : activeIntervals) {
            shadeDim(cursor, cIn);
            cursor = std::max(cursor, cOut);
        }
        shadeDim(cursor, state.totalTicks);
    }
    drawList->PopClipRect();

    drawTrackGrid(ctx, layout, scale);
    drawExportRange(ctx, layout, scale, allowInput);
    handleCanvasLongPress(pass);
    drawContextMenus(ctx);
    updateActiveDrags(pass);
    updatePlayheadAndBoxSelect(pass);

    drawMarkers(ctx, layout, scale);
    if (mSnapGuideTick >= 0) {
        float const guideX = scale.xAt(static_cast<float>(mSnapGuideTick));
        drawList->AddLine({guideX, layout.rulerTop}, {guideX, layout.bodyBottom}, theme::kIconHighlight, 1.5f);
    }

    auto const badge = computePlayheadBadge(
        layout.canvasLeft,
        layout.fullMax.x,
        layout.rulerTop,
        layout.headerHeight,
        scale,
        pass.displayTick,
        hasMarkerAt(ctx.state.project, pass.displayTick)
    );
    drawList->AddLine({badge.playheadX, layout.bodyTop}, {badge.playheadX, layout.bodyBottom}, theme::kPlayhead, 1.5f);
    {
        ImFont* const font     = ImGui::GetFont();
        float const   rounding = 3.0f * uiScale;
        drawList->AddRectFilled(
            {badge.badgeX, badge.badgeY},
            {badge.badgeX + badge.badgeW, badge.badgeY + badge.badgeH},
            theme::kPlayhead,
            rounding
        );
        float const contentX =
            badge.badgeX + (badge.badgeW - badge.textSize.x - badge.markerW - badge.markerGap) * 0.5f;
        if (badge.markerW > 0.0f) {
            // The same tag shape as the marker pins, in the label colour so it reads on the orange badge.
            float const flagH    = std::round(badge.textSize.y * 0.75f);
            float const flagTop  = std::round(badge.badgeY + (badge.badgeH - flagH) * 0.5f);
            float const shoulder = flagTop + flagH - std::round(badge.markerW * 0.5f);
            drawList->AddRectFilled({contentX, flagTop}, {contentX + badge.markerW, shoulder}, theme::kPlayheadLabel);
            drawList->AddTriangleFilled(
                {contentX, shoulder},
                {contentX + badge.markerW, shoulder},
                {contentX + badge.markerW * 0.5f, flagTop + flagH},
                theme::kPlayheadLabel
            );
        }
        drawList->AddText(
            font,
            badge.fontSize,
            {contentX + badge.markerW + badge.markerGap,
             std::floor(badge.badgeY + (badge.badgeH - badge.textSize.y) * 0.5f + 0.5f)},
            theme::kPlayheadLabel,
            badge.text.c_str()
        );
        float const halfW  = 4.0f * uiScale;
        float const capTop = badge.badgeY + badge.badgeH - 0.5f;
        float const capTip = layout.bodyTop + 1.5f * uiScale;
        drawList->AddTriangleFilled(
            {badge.playheadX - halfW, capTop},
            {badge.playheadX + halfW, capTop},
            {badge.playheadX, capTip},
            theme::kPlayhead
        );
    }
    drawList->PopClipRect();

    if (maxScrollY > 0.0f) {
        float const trackHeight = std::max(1.0f, visibleTrackHeight);
        float const thumbHeight = std::max(20.0f, trackHeight * trackHeight / std::max(1.0f, trackContentHeight));
        float const thumbTop    = layout.camerasTop + (trackHeight - thumbHeight) * (mScrollY / maxScrollY);
        drawList->AddRectFilled(
            {layout.fullMax.x - 5.0f, thumbTop},
            {layout.fullMax.x - 2.0f, thumbTop + thumbHeight},
            theme::withAlpha(theme::kScrollThumb, 200),
            2.0f
        );
    }

    float currentMaxScroll = maxScroll;
    if (allowInput && (ctx.gesture.pinchActive || ctx.gesture.twoFingerPanActive)) {
        ImVec2 const gestureCenter{ctx.gesture.pinchCenterX, ctx.gesture.pinchCenterY};
        if (contains({layout.canvasLeft, layout.rulerTop}, {layout.fullMax.x, layout.bodyBottom}, gestureCenter)) {
            if (ctx.gesture.pinchActive && ctx.gesture.pinchScaleDelta > 0.0f) {
                float const anchorX    = std::clamp(gestureCenter.x - layout.canvasLeft, 0.0f, layout.canvasWidth);
                float const anchorTick = scale.tickAtExact(layout.canvasLeft + anchorX);
                mZoomScale =
                    std::clamp(mZoomScale * ctx.gesture.pinchScaleDelta, kMinZoomScale, kMaxZoomScale);
                float const nextPixelsPerTick = fitPixelsPerTick * mZoomScale;
                currentMaxScroll = std::max(0.0f, state.totalTicks * nextPixelsPerTick - layout.canvasWidth);
                mScrollX         = std::clamp(anchorTick * nextPixelsPerTick - anchorX, 0.0f, currentMaxScroll);
            }
            if (ctx.gesture.twoFingerPanActive) {
                mScrollX = std::clamp(mScrollX - ctx.gesture.panDeltaX, 0.0f, currentMaxScroll);
                mScrollY = std::clamp(mScrollY - ctx.gesture.panDeltaY, 0.0f, maxScrollY);
            }
        }
    }

    ImVec2 const wheelMouse = ImGui::GetMousePos();
    bool const   canvasHovered =
        contains({layout.canvasLeft, layout.rulerTop}, {layout.fullMax.x, layout.bodyBottom}, wheelMouse);
    bool const trackListHovered = wheelMouse.x >= layout.listLeft && wheelMouse.x < layout.canvasLeft
                               && wheelMouse.y >= layout.camerasTop && wheelMouse.y < layout.bodyBottom;
    if (allowInput && (canvasHovered || trackListHovered) && ImGui::GetIO().MouseWheel != 0.0f) {
        float const wheel = ImGui::GetIO().MouseWheel;
        if (ImGui::GetIO().KeyAlt) {
            float const anchorX    = std::clamp(wheelMouse.x - layout.canvasLeft, 0.0f, layout.canvasWidth);
            float const anchorTick = scale.tickAtExact(layout.canvasLeft + anchorX);
            mZoomScale =
                std::clamp(mZoomScale * (wheel > 0.0f ? kZoomStep : 1.0f / kZoomStep), kMinZoomScale, kMaxZoomScale);
            float const nextPixelsPerTick = fitPixelsPerTick * mZoomScale;
            float const nextMaxScroll     = std::max(0.0f, state.totalTicks * nextPixelsPerTick - layout.canvasWidth);
            mScrollX                      = std::clamp(anchorTick * nextPixelsPerTick - anchorX, 0.0f, nextMaxScroll);
        } else if (canvasHovered && currentMaxScroll > 0.0f) {
            mScrollX = std::clamp(mScrollX - wheel * 60.0f, 0.0f, currentMaxScroll);
        } else {
            mScrollY = std::clamp(mScrollY - wheel * 45.0f, 0.0f, maxScrollY);
        }
    }

    drawRangeBar(ctx, layout, allowInput);
}

} // namespace playback::editor::ui
