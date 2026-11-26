#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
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
    int                  displayTick
) {
    float const          uiScale = metrics::scale();
    PlayheadBadgeMetrics out;
    out.playheadX = std::clamp(scale.xAt(static_cast<float>(displayTick)), canvasLeft, canvasRight);
    out.text      = formatTick(displayTick);
    out.fontSize  = std::max(10.5f, std::round(metrics::font() * 0.76f));
    out.textSize  = ImGui::GetFont()->CalcTextSizeA(out.fontSize, FLT_MAX, 0.0f, out.text.c_str());
    out.badgeW    = out.textSize.x + 9.0f * uiScale;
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

} // namespace timeline_detail

using namespace timeline_detail;

namespace {
constexpr float kBoxDragThreshold = 4.0f;
constexpr ImU32 kFreezeDelayTint        = IM_COL32(150, 232, 255, 255);
constexpr ImU32 kFreezeKeyFill          = IM_COL32(82, 205, 255, 255);
constexpr ImU32 kFreezeUnfreezeFill     = IM_COL32(118, 214, 152, 255);
constexpr ImU32 kFreezeUnfreezeOutline  = IM_COL32(236, 242, 248, 255);
constexpr ImU32 kTimelapseKeyFill        = IM_COL32(190, 136, 255, 255);
constexpr ImU32 kTimelapseInvalidFill    = IM_COL32(220, 68, 68, 72);
constexpr ImU32 kTimelapseInvalidEdge    = IM_COL32(235, 92, 82, 210);
constexpr ImU32 kTimelapseInvalidText    = IM_COL32(255, 118, 104, 255);
constexpr ImU32 kTimelapseInvalidKeyFill = IM_COL32(255, 95, 72, 255);
constexpr ImU32 kTimeOfDayKeyFill        = IM_COL32(250, 198, 92, 255);
constexpr ImU32 kAudioErrorEdge          = IM_COL32(235, 110, 82, 220);
constexpr ImU32 kAudioErrorText          = IM_COL32(255, 140, 118, 255);

using widgets::formatTick;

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
    bool        thirdPersonCustom = false,
    bool        hold              = false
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
    float         thickness = 1.0f
) {
    if (max.x <= min.x || max.y <= min.y || spacing <= 1.0f) return;
    float const height = max.y - min.y;
    drawList->PushClipRect(min, max, true);
    for (float x = min.x - height; x < max.x; x += spacing) {
        drawList->AddLine({x, max.y}, {x + height, min.y}, color, thickness);
    }
    drawList->PopClipRect();
}

// Symmetric log2 mapping centered at 1.0x: MinSpeedKeyframeValue at bottom, 1.0x at center, MaxSpeedKeyframeValue at
// top.
float speedToCurveY(double speed, float plotTop, float plotBottom) {
    double const minSpd = static_cast<double>(state::editing::model::MinSpeedKeyframeValue);
    double const maxSpd = static_cast<double>(state::editing::model::MaxSpeedKeyframeValue);
    double const safe   = std::clamp(std::isfinite(speed) ? speed : 1.0, minSpd, maxSpd);
    double       t      = 0.5;
    if (safe <= 1.0) {
        double const span = -std::log2(minSpd);
        t                 = span > 0.0 ? 0.5 * (1.0 + std::clamp(std::log2(safe) / span, -1.0, 0.0)) : 0.5;
    } else {
        double const span = std::log2(maxSpd);
        t                 = span > 0.0 ? 0.5 + 0.5 * std::clamp(std::log2(safe) / span, 0.0, 1.0) : 0.5;
    }
    return static_cast<float>(static_cast<double>(plotBottom) - t * static_cast<double>(plotBottom - plotTop));
}

float timeOfDayToCurveY(double timeOfDay, double minVal, double maxVal, float plotTop, float plotBottom) {
    double const span = std::max(1.0, maxVal - minVal);
    double const t    = std::clamp((timeOfDay - minVal) / span, 0.0, 1.0);
    return static_cast<float>(static_cast<double>(plotBottom) - t * static_cast<double>(plotBottom - plotTop));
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

std::string interpolationTypeLabel(state::editing::model::CameraInterpolationType type) {
    using Type = state::editing::model::CameraInterpolationType;
    switch (type) {
    case Type::Smooth:
        return "playback.refactorEditor.details.interpolationType.smooth"_tr();
    case Type::Linear:
        return "playback.refactorEditor.details.interpolationType.linear"_tr();
    case Type::EaseIn:
        return "playback.refactorEditor.details.interpolationType.easeIn"_tr();
    case Type::EaseOut:
        return "playback.refactorEditor.details.interpolationType.easeOut"_tr();
    case Type::EaseInOut:
        return "playback.refactorEditor.details.interpolationType.easeInOut"_tr();
    case Type::Hold:
        return "playback.refactorEditor.details.interpolationType.hold"_tr();
    case Type::Hermite:
        return "playback.refactorEditor.details.interpolationType.hermite"_tr();
    case Type::CubicBezier:
        return "playback.refactorEditor.details.interpolationType.cubicBezier"_tr();
    }
    return "playback.refactorEditor.details.interpolationType.smooth"_tr();
}

void drawDashedHorizontalLine(
    ImDrawList* drawList,
    float       x0,
    float       x1,
    float       y,
    ImU32       color,
    float       dashLen,
    float       gapLen,
    float       thickness = 1.0f
) {
    if (x1 <= x0 || dashLen <= 0.0f) return;
    float const step = dashLen + std::max(0.0f, gapLen);
    for (float x = x0; x < x1; x += step) {
        float const segEnd = std::min(x1, x + dashLen);
        drawList->AddLine({x, y}, {segEnd, y}, color, thickness);
    }
}

ImU32 weatherModeColor(state::editing::model::WeatherOverride mode) {
    using Weather = state::editing::model::WeatherOverride;
    switch (mode) {
    case Weather::Recorded:
        return IM_COL32(0x7c, 0x86, 0x94, 0xff);
    case Weather::Clear:
        return IM_COL32(0xee, 0xb6, 0x44, 0xff);
    case Weather::Overcast:
        return IM_COL32(0x8a, 0x9c, 0xb0, 0xff);
    case Weather::Rain:
        return IM_COL32(0x4a, 0x98, 0xe8, 0xff);
    case Weather::Snow:
        return IM_COL32(0x98, 0xdc, 0xf4, 0xff);
    case Weather::Thunder:
        return IM_COL32(0x9c, 0x76, 0xe8, 0xff);
    }
    return kWeatherAccent;
}

} // namespace

void TimelinePanel::draw(PanelContext const& ctx, bool allowInput) {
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
        mExportMarkerDrag  = 0;
        mExportDragInTick  = -1;
        mExportDragOutTick = -1;
    }
    mSnapGuideTick = -1;
    applyPendingSelection(ctx);

    mAnimator.beginFrame();
    mTrackTree.setSearch(mTrackSearch);
    mTrackTree.rebuild(*project);
    int displayTick = mPendingSeekTick >= 0 ? mPendingSeekTick : state.currentTick;
    if (mRulerDragTick >= 0) displayTick = mRulerDragTick;
    if (mPendingSeekTick >= 0 && state.currentTick == mPendingSeekTick) mPendingSeekTick = -1;

    ImVec2 const fullMin   = ImGui::GetCursorScreenPos();
    ImVec2 const available = ImGui::GetContentRegionAvail();
    if (available.x < 220.0f || available.y < 140.0f) return;

    float const uiScale = metrics::scale();
    Layout      layout;
    layout.fullMin        = fullMin;
    layout.fullMax        = {fullMin.x + available.x, fullMin.y + available.y};
    layout.titleBottom    = fullMin.y + metrics::toolbarRow();
    layout.sceneTabBottom = layout.titleBottom + metrics::sceneTabRow();
    layout.rulerTop       = layout.sceneTabBottom;
    layout.headerHeight   = metrics::ruler();
    layout.bodyTop        = layout.rulerTop + layout.headerHeight;
    layout.camerasTop     = layout.bodyTop;
    layout.bodyBottom     = layout.fullMax.y - metrics::rangeBar();

    float const toolStripW       = metrics::rail();
    layout.toolStripRight        = fullMin.x + toolStripW;
    layout.listLeft              = layout.toolStripRight;
    float const fontSize         = ImGui::GetFontSize();
    float const minimumListWidth = std::max(fontSize * 8.5f, 140.0f * uiScale);
    float const maxListWidth =
        std::max(minimumListWidth, available.x - toolStripW - std::max(fontSize * 12.0f, 180.0f * uiScale));
    layout.listWidth   = std::clamp(available.x * mTrackListWidthRatio, minimumListWidth, maxListWidth);
    layout.canvasLeft  = layout.listLeft + layout.listWidth + metrics::splitter();
    layout.canvasWidth = std::max(1.0f, layout.fullMax.x - layout.canvasLeft);

    auto* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(fullMin, layout.fullMax, theme::kTimelineBg);

    drawTitleRow(ctx, layout, displayTick);
    drawSceneTabs(ctx, layout, allowInput);
    drawToolStrip(ctx, layout, allowInput);

    float const fitPixelsPerTick = layout.canvasWidth / static_cast<float>(std::max(1, state.totalTicks));
    float const pixelsPerTick    = fitPixelsPerTick * mZoomScale;
    float const maxScroll        = std::max(0.0f, state.totalTicks * pixelsPerTick - layout.canvasWidth);
    mScrollX                     = std::clamp(mScrollX, 0.0f, maxScroll);

    TimelineScale const scale{layout.canvasLeft, layout.canvasWidth, pixelsPerTick, mScrollX, state.totalTicks};

    float trackContentHeight = 0.0f;
    for (auto const& row : mTrackTree.rows()) trackContentHeight += row.height;
    float const visibleTrackHeight = std::max(0.0f, layout.bodyBottom - layout.camerasTop);
    float const maxScrollY         = std::max(0.0f, trackContentHeight - visibleTrackHeight);
    mScrollY                       = std::clamp(mScrollY, 0.0f, maxScrollY);

    // The band is the gap between the track list and the canvas; the child windows on either side would take its hover.
    ImVec2 const listSplitterMin{layout.listLeft + layout.listWidth, layout.rulerTop};
    ImVec2 const listSplitterMax{layout.canvasLeft, layout.bodyBottom};
    ImGui::SetCursorScreenPos(listSplitterMin);
    ImGui::InvisibleButton(
        "##timeline-list-splitter",
        {listSplitterMax.x - listSplitterMin.x, listSplitterMax.y - listSplitterMin.y}
    );
    bool const listSplitterHovered = ImGui::IsItemHovered();
    bool const listSplitterActive  = ImGui::IsItemActive();
    if (listSplitterHovered || listSplitterActive) {
        ImGui::SetMouseCursor(listSplitterActive ? theme::kCursorGrabbing : theme::kCursorGrab);
    }
    if (allowInput && listSplitterActive && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        float const listRight = ImGui::GetMousePos().x - metrics::splitter() * 0.5f;
        mTrackListWidthRatio  = std::clamp((listRight - layout.listLeft) / available.x, 0.15f, 0.50f);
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

    auto tickFromMouse = [&] { return std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks); };
    auto snapTick      = [&](int tick) {
        tick = std::clamp(tick, 0, state.totalTicks);
        if (!mSnapEnabled) return tick;
        constexpr float GridTicks = static_cast<float>(kTicksPerSecond);
        return std::clamp(
            static_cast<int>(std::round(static_cast<float>(tick) / GridTicks) * GridTicks),
            0,
            state.totalTicks
        );
    };
    auto boundedKeyframeTick = [&](int tick) {
        auto const camera =
            std::ranges::find(project->cameras, mDraggingKeyframeCameraId, &state::editing::model::CameraEntity::id);
        if (camera == project->cameras.end()) return tick;
        auto const key = camera->keysByTick.find(mDraggingKeyframeStartTick);
        if (key == camera->keysByTick.end()) return tick;

        int minimum = 0;
        int maximum = state.totalTicks;
        if (key != camera->keysByTick.begin()) minimum = std::min(state.totalTicks, std::prev(key)->first + 1);
        auto const next = std::next(key);
        if (next != camera->keysByTick.end()) maximum = std::max(0, next->first - 1);
        if (minimum > maximum) return mDraggingKeyframeStartTick;
        return std::clamp(tick, minimum, maximum);
    };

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
    auto const   boxContains = [&](float x, float centerY) {
        float const reach = metrics::keyframeRadius();
        return x + reach >= boxMin.x && x - reach <= boxMax.x && centerY + reach >= boxMin.y
            && centerY - reach <= boxMax.y;
    };
    std::vector<state::editing::model::SelectedKeyframe> boxHits;
    std::vector<state::editing::model::SelectedClipCut>  cutBoxHits;
    std::vector<int>                                     timeOfDayBoxHits;
    std::vector<int>                                     weatherBoxHits;

    auto const*  selectedClip  = ctx.selection.getAs<state::editing::model::SelectedClip>();
    float const  keyRadius     = metrics::keyframeRadius();
    float const  keyHitRadius  = std::max(keyRadius, ctx.tokens.keyframeHitRadiusPx);
    float const  keyHitExtra   = ctx.tokens.isTouch() ? std::max(0.0f, ctx.tokens.keyframeHitRadiusPx - keyRadius) : 0.0f;
    bool         clickConsumed = false;
    bool const   shiftSnap     = ImGui::GetIO().KeyShift;
    ImVec2 const mouse         = ImGui::GetMousePos();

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
    auto const intervalEndForTick = [&](int tick) -> int {
        if (!state.cameraTimeline) return state.totalTicks;
        auto const& transitions = state.cameraTimeline->dimensionTransitionTicks();
        auto const  it          = std::lower_bound(transitions.begin(), transitions.end(), tick);
        return it == transitions.end() ? state.totalTicks : std::min(state.totalTicks, *it);
    };
    std::optional<keyframe::SpeedTimeMapping> audioTimeMapping;
    if (!project->audioTracks.empty()
        && (keyframe::hasActiveSpeedCurve(*project) || keyframe::hasActiveTimelapseTrack(*project))) {
        audioTimeMapping.emplace(*project);
    }
    for (auto const& row : mTrackTree.rows()) {
        float const rowBottom = y + row.height;
        if (rowBottom < layout.camerasTop || y > layout.bodyBottom) {
            y = rowBottom;
            ++bandIndex;
            continue;
        }
        float const vPad           = std::max(2.5f, std::round(3.0f * uiScale));
        float const blockTop       = y + vPad;
        float const blockBot       = rowBottom - vPad;
        float const speedTabH      = std::max(10.5f, std::round(11.0f * uiScale));
        float const keyCenterY     = std::round(blockTop + (blockBot - blockTop) * 0.515f);
        float const cornerFontSize = std::max(9.0f, std::round(metrics::font() * 0.58f));
        float const cornerH        = speedTabH;
        float const cornerCenterY  = blockTop + speedTabH * 0.5f;
        float const eyeIconSize    = std::max(9.0f, std::round(metrics::font() * 0.64f));
        float const belowFontSize  = std::max(8.5f, std::round(metrics::font() * 0.54f));

        // Rows carry their own band so real tracks stay distinct from the filler bands underneath.
        drawList->AddRectFilled(
            {layout.canvasLeft, std::max(y, layout.camerasTop)},
            {layout.fullMax.x, std::min(rowBottom, layout.bodyBottom)},
            bandIndex % 2 == 0 ? theme::kTimelineBg : theme::kTimelineTrackBg
        );
        drawList
            ->AddLine({layout.canvasLeft, rowBottom}, {layout.fullMax.x, rowBottom}, IM_COL32(0x22, 0x22, 0x26, 0xff));
        ++bandIndex;

        if (row.kind == TrackRowKind::Speed) {
            auto const& speedTrack   = project->speedTrack;
            bool const  trackEnabled = speedTrack.enabled;
            bool const  trackLocked  = speedTrack.locked;
            float const plotTop      = blockTop + 1.0f * uiScale;
            float const plotBottom   = blockBot - 1.0f * uiScale;
            float const centerY      = speedToCurveY(1.0, plotTop, plotBottom);
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            state::editing::model::SpeedTrack const* activeTrack = &speedTrack;
            state::editing::model::SpeedTrack        dragPreviewTrack;
            if (mDraggingSpeedKeyframeOriginTick >= 0 && mDraggingSpeedKeyframeTick >= 0
                && mDraggingSpeedKeyframeTick != mDraggingSpeedKeyframeOriginTick) {
                if (auto const it = speedTrack.keysByTick.find(mDraggingSpeedKeyframeOriginTick);
                    it != speedTrack.keysByTick.end()) {
                    dragPreviewTrack = speedTrack;
                    auto movedKey    = it->second;
                    dragPreviewTrack.keysByTick.erase(mDraggingSpeedKeyframeOriginTick);
                    dragPreviewTrack.keysByTick.emplace(mDraggingSpeedKeyframeTick, std::move(movedKey));
                    activeTrack = &dragPreviewTrack;
                }
            }

            // 1) Horizontal 1.0x dashed baseline and right-hand 1x label.
            ImU32 const baselineCol = theme::withAlpha(theme::kTextDim, trackEnabled ? 0x60 : 0x38);
            drawDashedHorizontalLine(
                drawList,
                layout.canvasLeft,
                layout.fullMax.x,
                centerY,
                baselineCol,
                4.0f * uiScale,
                4.0f * uiScale,
                1.0f
            );
            {
                float const   labelFontSize = std::max(8.5f, std::round(metrics::font() * 0.58f));
                ImFont* const labelFont     = ImGui::GetFont();
                char const*   oneX          = "1x";
                ImVec2 const  oneXSize      = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, oneX);
                float const   oneXX         = layout.fullMax.x - oneXSize.x - 5.0f * uiScale;
                float const oneXY = std::clamp(centerY - oneXSize.y - 1.0f * uiScale, plotTop, plotBottom - oneXSize.y);
                drawList->AddText(
                    labelFont,
                    labelFontSize,
                    {oneXX, oneXY},
                    theme::withAlpha(theme::kTextDim, trackEnabled ? 0xb0 : 0x60),
                    oneX
                );
            }

            // 2) Continuous speed curve and translucent fast/slow area fill when keyframes exist.
            if (!activeTrack->keysByTick.empty() && state.totalTicks > 0) {
                float const visX0 = std::max(layout.canvasLeft, scale.xAt(0.0f));
                float const visX1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(state.totalTicks)));
                if (visX1 > visX0) {
                    float const stepPx = std::max(2.0f, 3.0f * uiScale);
                    struct CurveSample {
                        float  x;
                        float  y;
                        double speed;
                    };
                    std::vector<CurveSample> samples;
                    samples.reserve(static_cast<size_t>((visX1 - visX0) / stepPx) + 2);
                    auto const appendSample = [&](float sx) {
                        long double const tick = std::clamp(
                            static_cast<long double>(scale.tickAtExact(sx)),
                            0.0L,
                            static_cast<long double>(state.totalTicks)
                        );
                        double const spd = keyframe::sampleSpeedTrackAt(*activeTrack, tick);
                        samples.push_back({sx, speedToCurveY(spd, plotTop, plotBottom), spd});
                    };
                    for (float sx = visX0; sx < visX1; sx += stepPx) {
                        appendSample(sx);
                    }
                    appendSample(visX1);

                    ImU32 const fastBase    = trackEnabled ? theme::kSpeedFast : theme::kTrackDisabled;
                    ImU32 const slowBase    = trackEnabled ? theme::kSpeedSlow : theme::kTrackDisabled;
                    ImU32 const neutralBase = trackEnabled ? theme::kAccent : theme::kTrackDisabled;
                    int const   fillAlpha   = trackEnabled ? 0x36 : 0x18;
                    ImU32 const fastFill    = theme::withAlpha(fastBase, fillAlpha);
                    ImU32 const slowFill    = theme::withAlpha(slowBase, fillAlpha);
                    float const strokeWidth = trackEnabled ? 1.8f : 1.25f;

                    for (size_t i = 1; i < samples.size(); ++i) {
                        auto const& p0 = samples[i - 1];
                        auto const& p1 = samples[i];

                        if ((p0.y - centerY) * (p1.y - centerY) < 0.0f) {
                            float const t  = (centerY - p0.y) / (p1.y - p0.y);
                            float const xc = p0.x + (p1.x - p0.x) * t;
                            drawList->AddTriangleFilled(
                                {p0.x, centerY},
                                {p0.x, p0.y},
                                {xc, centerY},
                                p0.y < centerY ? fastFill : slowFill
                            );
                            drawList->AddTriangleFilled(
                                {xc, centerY},
                                {p1.x, p1.y},
                                {p1.x, centerY},
                                p1.y < centerY ? fastFill : slowFill
                            );
                        } else if (p0.y < centerY - 0.5f || p1.y < centerY - 0.5f) {
                            drawList
                                ->AddQuadFilled({p0.x, centerY}, {p0.x, p0.y}, {p1.x, p1.y}, {p1.x, centerY}, fastFill);
                        } else if (p0.y > centerY + 0.5f || p1.y > centerY + 0.5f) {
                            drawList
                                ->AddQuadFilled({p0.x, centerY}, {p0.x, p0.y}, {p1.x, p1.y}, {p1.x, centerY}, slowFill);
                        }

                        double const midSpd = (p0.speed + p1.speed) * 0.5;
                        ImU32 const  segCol = midSpd > 1.005 ? fastBase : (midSpd < 0.995 ? slowBase : neutralBase);
                        drawList->AddLine({p0.x, p0.y}, {p1.x, p1.y}, segCol, strokeWidth);
                    }
                }
            }

            // 3) Hit-test speed keyframes on this lane.
            auto const         selectedSpeedTick = ctx.selection.selectedSpeedKeyframe();
            std::optional<int> hoveredSpeedKeyTick;
            float              hoveredSpeedKeyX      = 0.0f;
            float              hoveredSpeedKeyY      = centerY;
            float              hoveredSpeedKeyRadius = keyRadius;
            if (mouseInRow && mTool != TimelineTool::Razor) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, key] : speedTrack.keysByTick) {
                    bool const  dragging  = mDraggingSpeedKeyframeOriginTick == keyTick;
                    int const   drawnTick = dragging ? mDraggingSpeedKeyframeTick : keyTick;
                    float const kx        = scale.xAt(static_cast<float>(drawnTick));
                    if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
                    float const ky        = speedToCurveY(key.speed, plotTop, plotBottom);
                    bool const  sel       = selectedSpeedTick && *selectedSpeedTick == keyTick;
                    float const radius    = sel ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const dx        = std::abs(mouse.x - kx);
                    float const dy        = std::abs(mouse.y - ky);
                    if (dx <= hitRadius + 4.0f && dy <= hitRadius + 5.0f) {
                        float const dist = std::hypot(dx, dy);
                        if (dist < bestDist) {
                            bestDist              = dist;
                            hoveredSpeedKeyTick   = keyTick;
                            hoveredSpeedKeyX      = kx;
                            hoveredSpeedKeyY      = ky;
                            hoveredSpeedKeyRadius = radius;
                        }
                    }
                }
            }

            // 4) Speed keyframe hover tooltip and mouse interaction.
            bool const overSpeedKey = hoveredSpeedKeyTick.has_value();
            if (overSpeedKey) {
                if (mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mDraggingSpeedKeyframeOriginTick < 0) {
                    if (auto const keyIt = speedTrack.keysByTick.find(*hoveredSpeedKeyTick);
                        keyIt != speedTrack.keysByTick.end()) {
                        char speedBuf[32]{};
                        std::snprintf(speedBuf, sizeof(speedBuf), "%.2fx", keyIt->second.speed);
                        std::string const tip = formatTick(*hoveredSpeedKeyTick) + " ("
                                              + std::to_string(*hoveredSpeedKeyTick) + "t) · " + speedBuf + " · "
                                              + interpolationTypeLabel(keyIt->second.interpolationType);
                        widgets::hoverTooltip(tip.c_str());
                    }
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed          = true;
                    mSpeedKeyframeMenuTick = *hoveredSpeedKeyTick;
                    ctx.selection.selectSpeedKeyframe(*hoveredSpeedKeyTick);
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup(
                        "##timeline-speed-keyframe-menu",
                        {hoveredSpeedKeyX - hoveredSpeedKeyRadius, hoveredSpeedKeyY - hoveredSpeedKeyRadius},
                        {hoveredSpeedKeyX + hoveredSpeedKeyRadius, hoveredSpeedKeyY + hoveredSpeedKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredSpeedKeyTick;
                    ctx.selection.selectSpeedKeyframe(keyTick);
                    ctx.commands.showSelectionInspector();
                    if (trackLocked) {
                        submitSeek(ctx, keyTick);
                    } else {
                        mDraggingSpeedKeyframeOriginTick  = keyTick;
                        mDraggingSpeedKeyframeStartMouseX = mouse.x;
                        mDraggingSpeedKeyframeTick        = keyTick;
                        mDraggingSpeedKeyframeMoved       = false;
                    }
                }
            }

            // 5) Pen preview / Ctrl+Click / double-click / context menu / seek on empty speed lane.
            bool const penMode = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen =
                mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
            bool const         altBoxSelect = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
            std::optional<int> penPreviewTick;
            if (mouseInRow && !overSpeedKey && !trackLocked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick = std::clamp(penTick, 0, state.totalTicks);
                if (!speedTrack.keysByTick.contains(penTick)) penPreviewTick = penTick;
            }
            if (penPreviewTick.has_value()) {
                double const previewSpeed =
                    keyframe::sampleSpeedTrackAt(*activeTrack, static_cast<long double>(*penPreviewTick));
                float const penX = scale.xAt(static_cast<float>(*penPreviewTick));
                float const penY = speedToCurveY(previewSpeed, plotTop, plotBottom);
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    penY,
                    keyRadius,
                    theme::withAlpha(theme::kSpeedFast, 0x88),
                    theme::withAlpha(theme::kKeyframeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    EditorAction action{EditorActionType::AddSpeedKeyframe};
                    action.tick       = *penPreviewTick;
                    action.speedValue = static_cast<float>(previewSpeed);
                    ctx.submitAction(std::move(action));
                    queueSpeedKeyframeSelection(*penPreviewTick);
                    ctx.commands.showSelectionInspector();
                }
            } else if (mouseInRow && (!overSpeedKey || mTool == TimelineTool::BoxSelect) && !clickConsumed) {
                if (!overSpeedKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) tick = snapTick(tick);
                    mSpeedLaneMenuTick  = tick;
                    float const anchorX = scale.xAt(static_cast<float>(tick));
                    ctx.selection.selectSpeedTrack();
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup("##timeline-speed-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (!overSpeedKey && !trackLocked && mTool == TimelineTool::Select
                           && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (shiftSnap) {
                        addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
                    } else if (mSnapEnabled) {
                        addTick = snapTick(addTick);
                    }
                    addTick = std::clamp(addTick, 0, state.totalTicks);
                    if (!speedTrack.keysByTick.contains(addTick)) {
                        clickConsumed       = true;
                        float const sampled = static_cast<float>(
                            keyframe::sampleSpeedTrackAt(speedTrack, static_cast<long double>(addTick))
                        );
                        EditorAction action{EditorActionType::AddSpeedKeyframe};
                        action.tick       = addTick;
                        action.speedValue = sampled;
                        ctx.submitAction(std::move(action));
                        queueSpeedKeyframeSelection(addTick);
                        ctx.commands.showSelectionInspector();
                    }
                } else if (mTool != TimelineTool::BoxSelect && !altBoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    ctx.selection.selectSpeedTrack();
                    ctx.commands.showSelectionInspector();
                    submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                }
            }

            // 6) Draw speed keyframe diamond nodes on top of the curve.
            for (auto const& [keyTick, key] : speedTrack.keysByTick) {
                bool const  dragging  = mDraggingSpeedKeyframeOriginTick == keyTick;
                int const   drawnTick = dragging ? mDraggingSpeedKeyframeTick : keyTick;
                float const kx        = scale.xAt(static_cast<float>(drawnTick));
                if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
                float const ky       = speedToCurveY(key.speed, plotTop, plotBottom);
                bool const  selected = selectedSpeedTick && *selectedSpeedTick == keyTick;
                bool const  hovered  = hoveredSpeedKeyTick && *hoveredSpeedKeyTick == keyTick;
                bool const  lit      = selected || dragging;
                float const radius   = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
                ImU32 const nodeBase =
                    !trackEnabled ? theme::kKeyframeDisabled
                                  : (key.speed > 1.005f ? theme::kSpeedFast
                                                        : (key.speed < 0.995f ? theme::kSpeedSlow : theme::kAccent));
                ImU32 const fill    = lit ? theme::kKeyframeSelected : nodeBase;
                ImU32 const outline = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
                drawKeyframeDiamond(drawList, kx, ky, radius, fill, outline);
            }
        } else if (row.kind == TrackRowKind::Freeze) {
            auto const& freezeTrack  = project->freezeTrack;
            bool const  trackEnabled = freezeTrack.enabled;
            bool const  trackLocked  = freezeTrack.locked;
            float const bandTop      = blockTop + 3.0f * uiScale;
            float const bandBot      = blockBot - 3.0f * uiScale;
            float const bandCenterY  = (bandTop + bandBot) * 0.5f;
            float const bandRounding = 3.0f * uiScale;
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            state::editing::model::FreezeTrack const* activeTrack = &freezeTrack;
            state::editing::model::FreezeTrack        dragPreviewTrack;
            if (mDraggingFreezeKeyframeOriginTick >= 0 && mDraggingFreezeKeyframeTick >= 0
                && mDraggingFreezeKeyframeTick != mDraggingFreezeKeyframeOriginTick) {
                if (auto const it = freezeTrack.keysByTick.find(mDraggingFreezeKeyframeOriginTick);
                    it != freezeTrack.keysByTick.end()) {
                    dragPreviewTrack = freezeTrack;
                    auto movedKey    = it->second;
                    dragPreviewTrack.keysByTick.erase(mDraggingFreezeKeyframeOriginTick);
                    dragPreviewTrack.keysByTick.emplace(mDraggingFreezeKeyframeTick, std::move(movedKey));
                    activeTrack = &dragPreviewTrack;
                }
            }

            // 1) Subtle horizontal guide line and freeze span bands (with ease-in ramp for slowdown delay).
            drawDashedHorizontalLine(
                drawList,
                layout.canvasLeft,
                layout.fullMax.x,
                bandCenterY,
                theme::withAlpha(theme::kTextDim, trackEnabled ? 0x48 : 0x28),
                5.0f * uiScale,
                4.0f * uiScale,
                1.0f
            );

            state::editing::model::FreezeTrack        spanSource;
            state::editing::model::FreezeTrack const* spanTrack = activeTrack;
            if (!spanTrack->enabled) {
                spanSource         = *spanTrack;
                spanSource.enabled = true;
                spanTrack          = &spanSource;
            }
            auto const  spans     = keyframe::collectFreezeSpans(*spanTrack, std::max(1, project->totalTicks));
            ImU32 const spanBase  = trackEnabled ? kFreezeAccent : theme::kTrackDisabled;
            ImU32 const spanFill  = theme::withAlpha(spanBase, trackEnabled ? 0x44 : 0x28);
            ImU32 const spanEdge  = theme::withAlpha(spanBase, trackEnabled ? 0xc0 : 0x70);
            ImU32 const delayTint = trackEnabled ? kFreezeDelayTint : theme::kTrackDisabled;
            ImU32 const delayFill = theme::withAlpha(delayTint, trackEnabled ? 0x58 : 0x30);
            ImU32 const delayLine = theme::withAlpha(delayTint, trackEnabled ? 0xd8 : 0x78);

            for (auto const& span : spans) {
                float const rawX0 = scale.xAt(static_cast<float>(span.startTick));
                float const rawX1 = scale.xAt(static_cast<float>(span.endTick));
                float const x0    = std::max(layout.canvasLeft, rawX0);
                float const x1    = std::min(layout.fullMax.x, rawX1);
                if (x1 <= x0) continue;

                drawList->AddRectFilled({x0, bandTop}, {x1, bandBot}, spanFill, bandRounding);
                if (span.frozenDelay > 0) {
                    int const   delayEndTick = std::min(span.endTick, span.startTick + span.frozenDelay);
                    float const rawDelayX1   = scale.xAt(static_cast<float>(delayEndTick));
                    float const delayX0      = std::max(layout.canvasLeft, rawX0);
                    float const delayX1      = std::min(x1, rawDelayX1);
                    if (delayX1 > delayX0) {
                        float const rampSpan = std::max(1.0f, rawDelayX1 - rawX0);
                        float const t0       = std::clamp((delayX0 - rawX0) / rampSpan, 0.0f, 1.0f);
                        float const t1       = std::clamp((delayX1 - rawX0) / rampSpan, 0.0f, 1.0f);
                        float const y0       = bandBot - (bandBot - bandTop) * t0;
                        float const y1       = bandBot - (bandBot - bandTop) * t1;
                        drawList->AddRectFilled(
                            {delayX0, bandTop},
                            {delayX1, bandBot},
                            theme::withAlpha(delayTint, trackEnabled ? 0x26 : 0x16)
                        );
                        drawList->AddQuadFilled(
                            {delayX0, bandBot},
                            {delayX0, y0},
                            {delayX1, y1},
                            {delayX1, bandBot},
                            delayFill
                        );
                        drawList->AddLine({delayX0, y0}, {delayX1, y1}, delayLine, 1.5f);
                    }
                }
                drawList->AddRect({x0, bandTop}, {x1, bandBot}, spanEdge, bandRounding, 0, 1.0f);
            }

            // 2) Hit-test freeze keyframes on this lane.
            auto const         selectedFreezeTick = ctx.selection.selectedFreezeKeyframe();
            std::optional<int> hoveredFreezeKeyTick;
            float              hoveredFreezeKeyX      = 0.0f;
            float              hoveredFreezeKeyRadius = keyRadius;
            if (mouseInRow && mTool != TimelineTool::Razor) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, key] : freezeTrack.keysByTick) {
                    bool const  dragging  = mDraggingFreezeKeyframeOriginTick == keyTick;
                    int const   drawnTick = dragging ? mDraggingFreezeKeyframeTick : keyTick;
                    float const kx        = scale.xAt(static_cast<float>(drawnTick));
                    if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
                    bool const  sel       = selectedFreezeTick && *selectedFreezeTick == keyTick;
                    float const radius    = sel ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const dx        = std::abs(mouse.x - kx);
                    float const dy        = std::abs(mouse.y - bandCenterY);
                    if (dx <= hitRadius + 4.0f && dy <= hitRadius + 5.0f) {
                        float const dist = std::hypot(dx, dy);
                        if (dist < bestDist) {
                            bestDist               = dist;
                            hoveredFreezeKeyTick   = keyTick;
                            hoveredFreezeKeyX      = kx;
                            hoveredFreezeKeyRadius = radius;
                        }
                    }
                }
            }

            // 3) Freeze keyframe hover tooltip and mouse interaction.
            bool const overFreezeKey = hoveredFreezeKeyTick.has_value();
            if (overFreezeKey) {
                if (mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mDraggingFreezeKeyframeOriginTick < 0) {
                    if (auto const keyIt = freezeTrack.keysByTick.find(*hoveredFreezeKeyTick);
                        keyIt != freezeTrack.keysByTick.end()) {
                        std::string tip = formatTick(*hoveredFreezeKeyTick) + " ("
                                        + std::to_string(*hoveredFreezeKeyTick) + "t) · "
                                        + (keyIt->second.frozen ? "playback.refactorEditor.freeze.frozenState"_tr()
                                                                : "playback.refactorEditor.freeze.unfrozenState"_tr());
                        if (keyIt->second.frozen && keyIt->second.frozenDelay > 0) {
                            tip += " · " + "playback.refactorEditor.freeze.slowdownDelay"_tr() + " "
                                 + std::to_string(keyIt->second.frozenDelay) + "t";
                        }
                        widgets::hoverTooltip(tip.c_str());
                    }
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed           = true;
                    mFreezeKeyframeMenuTick = *hoveredFreezeKeyTick;
                    ctx.selection.selectFreezeKeyframe(*hoveredFreezeKeyTick);
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup(
                        "##timeline-freeze-keyframe-menu",
                        {hoveredFreezeKeyX - hoveredFreezeKeyRadius, bandCenterY - hoveredFreezeKeyRadius},
                        {hoveredFreezeKeyX + hoveredFreezeKeyRadius, bandCenterY + hoveredFreezeKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredFreezeKeyTick;
                    ctx.selection.selectFreezeKeyframe(keyTick);
                    ctx.commands.showSelectionInspector();
                    if (trackLocked) {
                        submitSeek(ctx, keyTick);
                    } else {
                        mDraggingFreezeKeyframeOriginTick  = keyTick;
                        mDraggingFreezeKeyframeStartMouseX = mouse.x;
                        mDraggingFreezeKeyframeTick        = keyTick;
                        mDraggingFreezeKeyframeMoved       = false;
                    }
                }
            }

            // 4) Pen preview / Ctrl+Click / double-click / context menu / seek on empty freeze lane.
            bool const penMode = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen =
                mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
            bool const         altBoxSelect = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
            std::optional<int> penPreviewTick;
            if (mouseInRow && !overFreezeKey && !trackLocked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick = std::clamp(penTick, 0, state.totalTicks);
                if (!freezeTrack.keysByTick.contains(penTick)) penPreviewTick = penTick;
            }
            if (penPreviewTick.has_value()) {
                bool const  previewFrozen = defaultFreezeStateAt(*activeTrack, *penPreviewTick);
                float const penX          = scale.xAt(static_cast<float>(*penPreviewTick));
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    bandCenterY,
                    keyRadius,
                    theme::withAlpha(previewFrozen ? kFreezeKeyFill : kFreezeUnfreezeFill, 0x88),
                    theme::withAlpha(previewFrozen ? theme::kKeyframeOutline : kFreezeUnfreezeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    addFreezeKeyframeAt(ctx, *penPreviewTick);
                }
            } else if (mouseInRow && (!overFreezeKey || mTool == TimelineTool::BoxSelect) && !clickConsumed) {
                if (!overFreezeKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) tick = snapTick(tick);
                    mFreezeLaneMenuTick = tick;
                    float const anchorX = scale.xAt(static_cast<float>(tick));
                    ctx.selection.selectFreezeTrack();
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup("##timeline-freeze-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (!overFreezeKey && !trackLocked && mTool == TimelineTool::Select
                           && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (shiftSnap) {
                        addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
                    } else if (mSnapEnabled) {
                        addTick = snapTick(addTick);
                    }
                    addTick = std::clamp(addTick, 0, state.totalTicks);
                    if (!freezeTrack.keysByTick.contains(addTick)) {
                        clickConsumed = true;
                        addFreezeKeyframeAt(ctx, addTick);
                    }
                } else if (mTool != TimelineTool::BoxSelect && !altBoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    ctx.selection.selectFreezeTrack();
                    ctx.commands.showSelectionInspector();
                    submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                }
            }

            // 5) Draw freeze keyframe diamond nodes.
            for (auto const& [keyTick, key] : freezeTrack.keysByTick) {
                bool const  dragging  = mDraggingFreezeKeyframeOriginTick == keyTick;
                int const   drawnTick = dragging ? mDraggingFreezeKeyframeTick : keyTick;
                float const kx        = scale.xAt(static_cast<float>(drawnTick));
                if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
                bool const  selected = selectedFreezeTick && *selectedFreezeTick == keyTick;
                bool const  hovered  = hoveredFreezeKeyTick && *hoveredFreezeKeyTick == keyTick;
                bool const  lit      = selected || dragging;
                float const radius   = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
                ImU32 const fill =
                    !trackEnabled ? theme::kKeyframeDisabled : (key.frozen ? kFreezeKeyFill : kFreezeUnfreezeFill);
                ImU32 const outline =
                    lit ? theme::kKeyframeSelected : (key.frozen ? theme::kKeyframeOutline : kFreezeUnfreezeOutline);
                drawKeyframeDiamond(drawList, kx, bandCenterY, radius, fill, outline);
            }
        } else if (row.kind == TrackRowKind::Timelapse) {
            auto const& timelapseTrack = project->timelapseTrack;
            bool const  trackEnabled   = timelapseTrack.enabled;
            bool const  trackLocked    = timelapseTrack.locked;
            float const bandTop        = blockTop + 3.0f * uiScale;
            float const bandBot        = blockBot - 3.0f * uiScale;
            float const bandCenterY    = (bandTop + bandBot) * 0.5f;
            float const bandRounding   = 3.0f * uiScale;
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            state::editing::model::TimelapseTrack const* activeTrack = &timelapseTrack;
            state::editing::model::TimelapseTrack        dragPreviewTrack;
            if (mDraggingTimelapseKeyframeOriginTick >= 0 && mDraggingTimelapseKeyframeTick >= 0
                && mDraggingTimelapseKeyframeTick != mDraggingTimelapseKeyframeOriginTick) {
                if (auto const it = timelapseTrack.keysByTick.find(mDraggingTimelapseKeyframeOriginTick);
                    it != timelapseTrack.keysByTick.end()) {
                    dragPreviewTrack = timelapseTrack;
                    auto movedKey    = it->second;
                    dragPreviewTrack.keysByTick.erase(mDraggingTimelapseKeyframeOriginTick);
                    dragPreviewTrack.keysByTick.emplace(mDraggingTimelapseKeyframeTick, std::move(movedKey));
                    activeTrack = &dragPreviewTrack;
                }
            }

            // 1) Guide line and mapped timelapse segments with output duration/speed labels.
            drawDashedHorizontalLine(
                drawList,
                layout.canvasLeft,
                layout.fullMax.x,
                bandCenterY,
                theme::withAlpha(theme::kTextDim, trackEnabled ? 0x48 : 0x28),
                5.0f * uiScale,
                4.0f * uiScale,
                1.0f
            );

            auto const    segments = keyframe::collectTimelapseSegments(*activeTrack);
            ImU32 const   segBase  = trackEnabled ? kTimelapseAccent : theme::kTrackDisabled;
            ImU32 const   segFill  = theme::withAlpha(segBase, trackEnabled ? 0x44 : 0x26);
            ImU32 const   segEdge  = theme::withAlpha(segBase, trackEnabled ? 0xc0 : 0x6c);
            ImU32 const   invFill  = trackEnabled ? kTimelapseInvalidFill : theme::withAlpha(kTimelapseInvalidFill, 36);
            ImU32 const   invEdge  = trackEnabled ? kTimelapseInvalidEdge : theme::withAlpha(kTimelapseInvalidEdge, 96);
            float const   labelFontSize = std::max(8.5f, std::round(metrics::font() * 0.58f));
            ImFont* const labelFont     = ImGui::GetFont();

            for (auto const& seg : segments) {
                float const rawX0 = scale.xAt(static_cast<float>(seg.startTick));
                float const rawX1 = scale.xAt(static_cast<float>(seg.endTick));
                float const x0    = std::max(layout.canvasLeft, rawX0);
                float const x1    = std::min(layout.fullMax.x, rawX1);
                if (x1 <= x0) continue;

                float const availW = (x1 - x0) - 8.0f * uiScale;
                if (seg.valid) {
                    drawList->AddRectFilled({x0, bandTop}, {x1, bandBot}, segFill, bandRounding);
                    drawList->AddRect({x0, bandTop}, {x1, bandBot}, segEdge, bandRounding, 0, 1.0f);
                    if (availW > 8.0f * uiScale) {
                        std::string const durStr = formatTick(std::max(0, seg.endOutputTicks - seg.startOutputTicks));
                        char              speedBuf[32]{};
                        std::snprintf(speedBuf, sizeof(speedBuf), "%.1fx", seg.speed);
                        std::string const fullLabel = durStr + " (" + speedBuf + ")";
                        std::string       text;
                        ImVec2 const      fullSize =
                            labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, fullLabel.c_str());
                        if (fullSize.x <= availW) {
                            text = fullLabel;
                        } else {
                            ImVec2 const durSize =
                                labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, durStr.c_str());
                            if (durSize.x <= availW) {
                                text = durStr;
                            }
                        }
                        if (!text.empty()) {
                            ImVec2 const textSize =
                                labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, text.c_str());
                            float const  tx = x0 + ((x1 - x0) - textSize.x) * 0.5f;
                            float const  ty = std::floor(bandCenterY - textSize.y * 0.5f + 0.5f);
                            ImVec4 const textClip{x0 + 2.0f, bandTop, x1 - 2.0f, bandBot};
                            drawList->AddText(
                                labelFont,
                                labelFontSize,
                                {tx, ty},
                                trackEnabled ? theme::kText : theme::kTextDim,
                                text.c_str(),
                                nullptr,
                                0.0f,
                                &textClip
                            );
                        }
                    }
                } else {
                    drawList->AddRectFilled({x0, bandTop}, {x1, bandBot}, invFill, bandRounding);
                    drawList->AddRect({x0, bandTop}, {x1, bandBot}, invEdge, bandRounding, 0, 1.0f);
                    if (availW > 8.0f * uiScale) {
                        std::string const invalidLabel = "playback.refactorEditor.timelapse.invalidSegment"_tr();
                        ImVec2 const      textSize =
                            labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, invalidLabel.c_str());
                        if (textSize.x <= availW) {
                            float const  tx = x0 + ((x1 - x0) - textSize.x) * 0.5f;
                            float const  ty = std::floor(bandCenterY - textSize.y * 0.5f + 0.5f);
                            ImVec4 const textClip{x0 + 2.0f, bandTop, x1 - 2.0f, bandBot};
                            drawList->AddText(
                                labelFont,
                                labelFontSize,
                                {tx, ty},
                                trackEnabled ? kTimelapseInvalidText : theme::kTextDim,
                                invalidLabel.c_str(),
                                nullptr,
                                0.0f,
                                &textClip
                            );
                        }
                    }
                }
            }

            // 2) Hit-test timelapse keyframes on this lane.
            auto const         selectedTimelapseTick = ctx.selection.selectedTimelapseKeyframe();
            std::optional<int> hoveredTimelapseKeyTick;
            float              hoveredTimelapseKeyX      = 0.0f;
            float              hoveredTimelapseKeyRadius = keyRadius;
            if (mouseInRow && mTool != TimelineTool::Razor) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, _] : timelapseTrack.keysByTick) {
                    bool const  dragging  = mDraggingTimelapseKeyframeOriginTick == keyTick;
                    int const   drawnTick = dragging ? mDraggingTimelapseKeyframeTick : keyTick;
                    float const kx        = scale.xAt(static_cast<float>(drawnTick));
                    if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
                    bool const  sel       = selectedTimelapseTick && *selectedTimelapseTick == keyTick;
                    float const radius    = sel ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const dx        = std::abs(mouse.x - kx);
                    float const dy        = std::abs(mouse.y - bandCenterY);
                    if (dx <= hitRadius + 4.0f && dy <= hitRadius + 5.0f) {
                        float const dist = std::hypot(dx, dy);
                        if (dist < bestDist) {
                            bestDist                  = dist;
                            hoveredTimelapseKeyTick   = keyTick;
                            hoveredTimelapseKeyX      = kx;
                            hoveredTimelapseKeyRadius = radius;
                        }
                    }
                }
            }

            // 3) Timelapse keyframe hover tooltip and mouse interaction.
            bool const overTimelapseKey = hoveredTimelapseKeyTick.has_value();
            if (overTimelapseKey) {
                if (mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mDraggingTimelapseKeyframeOriginTick < 0) {
                    if (auto const keyIt = timelapseTrack.keysByTick.find(*hoveredTimelapseKeyTick);
                        keyIt != timelapseTrack.keysByTick.end()) {
                        std::string tip = formatTick(*hoveredTimelapseKeyTick) + " ("
                                        + std::to_string(*hoveredTimelapseKeyTick) + "t) -> "
                                        + "playback.refactorEditor.timelapse.outputTime"_tr() + " "
                                        + formatTick(keyIt->second.outputTicks) + " ("
                                        + std::to_string(keyIt->second.outputTicks) + "t)";
                        if (timelapseTrack.keysByTick.size() == 1) {
                            tip += "\n" + "playback.refactorEditor.timelapse.requiresTwoKeyframes"_tr();
                        }
                        if (keyIt != timelapseTrack.keysByTick.begin()
                            && std::prev(keyIt)->second.outputTicks >= keyIt->second.outputTicks) {
                            tip += "\n" + "playback.refactorEditor.timelapse.invalidOrderHint"_tr();
                        }
                        widgets::hoverTooltip(tip.c_str());
                    }
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed              = true;
                    mTimelapseKeyframeMenuTick = *hoveredTimelapseKeyTick;
                    ctx.selection.selectTimelapseKeyframe(*hoveredTimelapseKeyTick);
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup(
                        "##timeline-timelapse-keyframe-menu",
                        {hoveredTimelapseKeyX - hoveredTimelapseKeyRadius, bandCenterY - hoveredTimelapseKeyRadius},
                        {hoveredTimelapseKeyX + hoveredTimelapseKeyRadius, bandCenterY + hoveredTimelapseKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredTimelapseKeyTick;
                    ctx.selection.selectTimelapseKeyframe(keyTick);
                    ctx.commands.showSelectionInspector();
                    if (trackLocked) {
                        submitSeek(ctx, keyTick);
                    } else {
                        mDraggingTimelapseKeyframeOriginTick  = keyTick;
                        mDraggingTimelapseKeyframeStartMouseX = mouse.x;
                        mDraggingTimelapseKeyframeTick        = keyTick;
                        mDraggingTimelapseKeyframeMoved       = false;
                    }
                }
            }

            // 4) Pen preview / Ctrl+Click / double-click / context menu / seek on empty timelapse lane.
            bool const penMode = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen =
                mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
            bool const         altBoxSelect = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
            std::optional<int> penPreviewTick;
            if (mouseInRow && !overTimelapseKey && !trackLocked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick = std::clamp(penTick, 0, state.totalTicks);
                if (!timelapseTrack.keysByTick.contains(penTick)) penPreviewTick = penTick;
            }
            if (penPreviewTick.has_value()) {
                float const penX = scale.xAt(static_cast<float>(*penPreviewTick));
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    bandCenterY,
                    keyRadius,
                    theme::withAlpha(kTimelapseKeyFill, 0x88),
                    theme::withAlpha(theme::kKeyframeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    addTimelapseKeyframeAt(ctx, *penPreviewTick);
                }
            } else if (mouseInRow && (!overTimelapseKey || mTool == TimelineTool::BoxSelect) && !clickConsumed) {
                if (!overTimelapseKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) tick = snapTick(tick);
                    mTimelapseLaneMenuTick = tick;
                    float const anchorX    = scale.xAt(static_cast<float>(tick));
                    ctx.selection.selectTimelapseTrack();
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup("##timeline-timelapse-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (!overTimelapseKey && !trackLocked && mTool == TimelineTool::Select
                           && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (shiftSnap) {
                        addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
                    } else if (mSnapEnabled) {
                        addTick = snapTick(addTick);
                    }
                    addTick = std::clamp(addTick, 0, state.totalTicks);
                    if (!timelapseTrack.keysByTick.contains(addTick)) {
                        clickConsumed = true;
                        addTimelapseKeyframeAt(ctx, addTick);
                    }
                } else if (mTool != TimelineTool::BoxSelect && !altBoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    ctx.selection.selectTimelapseTrack();
                    ctx.commands.showSelectionInspector();
                    submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                }
            }

            // 5) Draw timelapse keyframe diamond nodes.
            bool const singleKey = activeTrack->keysByTick.size() == 1;
            for (auto const& [keyTick, _] : timelapseTrack.keysByTick) {
                bool const  dragging  = mDraggingTimelapseKeyframeOriginTick == keyTick;
                int const   drawnTick = dragging ? mDraggingTimelapseKeyframeTick : keyTick;
                float const kx        = scale.xAt(static_cast<float>(drawnTick));
                if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
                bool const  selected = selectedTimelapseTick && *selectedTimelapseTick == keyTick;
                bool const  hovered  = hoveredTimelapseKeyTick && *hoveredTimelapseKeyTick == keyTick;
                bool const  lit      = selected || dragging;
                float const radius   = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
                auto const  activeIt = activeTrack->keysByTick.find(drawnTick);
                bool const  conflict = activeIt != activeTrack->keysByTick.end()
                                   && activeIt != activeTrack->keysByTick.begin()
                                   && std::prev(activeIt)->second.outputTicks >= activeIt->second.outputTicks;
                bool const  isWarning = singleKey || conflict;
                ImU32 const fill      = !trackEnabled ? theme::kKeyframeDisabled
                                                      : (isWarning ? kTimelapseInvalidKeyFill : kTimelapseKeyFill);
                ImU32 const outline   = lit ? theme::kKeyframeSelected : theme::kKeyframeOutline;
                drawKeyframeDiamond(drawList, kx, bandCenterY, radius, fill, outline);
            }
        } else if (row.kind == TrackRowKind::TimeOfDay) {
            auto const& timeOfDayTrack = project->timeOfDayTrack;
            bool const  trackEnabled   = timeOfDayTrack.enabled;
            bool const  trackLocked    = timeOfDayTrack.locked;
            float const plotTop        = blockTop + 1.0f * uiScale;
            float const plotBottom     = blockBot - 1.0f * uiScale;
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            auto const drawnTickForTodKey = [&](int keyTick, bool selected) {
                if (mTimeOfDayGroupDrag && selected) return keyTick + mTimeOfDayGroupDragDelta;
                if (!mTimeOfDayGroupDrag && mDraggingTimeOfDayKeyframeOriginTick == keyTick) {
                    return mDraggingTimeOfDayKeyframeTick;
                }
                return keyTick;
            };

            state::editing::model::TimeOfDayTrack const* activeTrack = &timeOfDayTrack;
            state::editing::model::TimeOfDayTrack        dragPreviewTrack;
            if (mTimeOfDayGroupDrag && mTimeOfDayGroupDragDelta != 0) {
                dragPreviewTrack = timeOfDayTrack;
                std::vector<std::pair<int, state::editing::model::TimeOfDayKeyframe>> movedKeys;
                for (int const tick : ctx.selection.selectedTimeOfDayKeyframes()) {
                    if (auto node = dragPreviewTrack.keysByTick.extract(tick); !node.empty()) {
                        movedKeys.emplace_back(tick + mTimeOfDayGroupDragDelta, std::move(node.mapped()));
                    }
                }
                for (auto& [tick, key] : movedKeys) {
                    dragPreviewTrack.keysByTick.emplace(tick, std::move(key));
                }
                activeTrack = &dragPreviewTrack;
            } else if (!mTimeOfDayGroupDrag && mDraggingTimeOfDayKeyframeOriginTick >= 0
                       && mDraggingTimeOfDayKeyframeTick >= 0
                       && mDraggingTimeOfDayKeyframeTick != mDraggingTimeOfDayKeyframeOriginTick) {
                if (auto const it = timeOfDayTrack.keysByTick.find(mDraggingTimeOfDayKeyframeOriginTick);
                    it != timeOfDayTrack.keysByTick.end()) {
                    dragPreviewTrack = timeOfDayTrack;
                    auto movedKey    = it->second;
                    dragPreviewTrack.keysByTick.erase(mDraggingTimeOfDayKeyframeOriginTick);
                    dragPreviewTrack.keysByTick.emplace(mDraggingTimeOfDayKeyframeTick, std::move(movedKey));
                    activeTrack = &dragPreviewTrack;
                }
            }

            state::editing::model::TimeOfDayTrack evalTrackStorage;
            auto const*                           evalTrack = activeTrack;
            if (!activeTrack->enabled && !activeTrack->keysByTick.empty()) {
                evalTrackStorage         = *activeTrack;
                evalTrackStorage.enabled = true;
                evalTrack                = &evalTrackStorage;
            }

            double minTod = 0.0;
            double maxTod = static_cast<double>(state::editing::model::DayCycleTicks);
            for (auto const& [_, key] : activeTrack->keysByTick) {
                maxTod = std::max(maxTod, static_cast<double>(key.timeOfDay));
            }

            struct TodCurveSample {
                float  x;
                double value;
            };
            std::vector<TodCurveSample> samples;
            if (!activeTrack->keysByTick.empty() && state.totalTicks > 0) {
                float const visX0 = std::max(layout.canvasLeft, scale.xAt(0.0f));
                float const visX1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(state.totalTicks)));
                if (visX1 > visX0) {
                    float const stepPx = std::max(2.0f, 3.0f * uiScale);
                    samples.reserve(static_cast<size_t>((visX1 - visX0) / stepPx) + 2);
                    auto const appendSample = [&](float sx) {
                        double const tick = std::clamp(
                            static_cast<double>(scale.tickAtExact(sx)),
                            0.0,
                            static_cast<double>(state.totalTicks)
                        );
                        if (auto const val = keyframe::evaluateTimeOfDayAt(*evalTrack, tick)) {
                            maxTod = std::max(maxTod, *val);
                            samples.push_back({sx, *val});
                        }
                    };
                    for (float sx = visX0; sx < visX1; sx += stepPx) {
                        appendSample(sx);
                    }
                    appendSample(visX1);
                }
            }

            // 1) Horizontal midpoint guide (18:00 / 12000 ticks on a 0..24000 day cycle).
            float const guideY   = timeOfDayToCurveY(12000.0, minTod, maxTod, plotTop, plotBottom);
            ImU32 const guideCol = theme::withAlpha(theme::kTextDim, trackEnabled ? 0x60 : 0x38);
            drawDashedHorizontalLine(
                drawList,
                layout.canvasLeft,
                layout.fullMax.x,
                guideY,
                guideCol,
                4.0f * uiScale,
                4.0f * uiScale,
                1.0f
            );
            {
                float const   labelFontSize = std::max(8.5f, std::round(metrics::font() * 0.58f));
                ImFont* const labelFont     = ImGui::GetFont();
                char const*   midLabel      = "18:00";
                ImVec2 const  midSize       = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, midLabel);
                float const   midX          = layout.fullMax.x - midSize.x - 5.0f * uiScale;
                float const   midY = std::clamp(guideY - midSize.y - 1.0f * uiScale, plotTop, plotBottom - midSize.y);
                drawList->AddText(
                    labelFont,
                    labelFontSize,
                    {midX, midY},
                    theme::withAlpha(theme::kTextDim, trackEnabled ? 0xb0 : 0x60),
                    midLabel
                );
            }

            // 2) Continuous interpolated time-of-day curve and translucent warm amber fill.
            if (samples.size() >= 2) {
                ImU32 const curveCol    = trackEnabled ? kTimeOfDayAccent : theme::kTrackDisabled;
                ImU32 const fillCol     = theme::withAlpha(curveCol, trackEnabled ? 0x2c : 0x14);
                float const strokeWidth = trackEnabled ? 1.8f : 1.25f;
                for (size_t i = 1; i < samples.size(); ++i) {
                    float const x0 = samples[i - 1].x;
                    float const y0 = timeOfDayToCurveY(samples[i - 1].value, minTod, maxTod, plotTop, plotBottom);
                    float const x1 = samples[i].x;
                    float const y1 = timeOfDayToCurveY(samples[i].value, minTod, maxTod, plotTop, plotBottom);
                    drawList->AddQuadFilled({x0, plotBottom}, {x0, y0}, {x1, y1}, {x1, plotBottom}, fillCol);
                    drawList->AddLine({x0, y0}, {x1, y1}, curveCol, strokeWidth);
                }
            }

            // 3) Hit-test time-of-day keyframes on this lane.
            std::optional<int> hoveredTodKeyTick;
            float              hoveredTodKeyX        = 0.0f;
            float              hoveredTodKeyY        = (plotTop + plotBottom) * 0.5f;
            float              hoveredTodKeyRadius   = keyRadius;
            bool               hoveredTodKeySelected = false;
            if (mouseInRow && mTool != TimelineTool::Razor) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, key] : timeOfDayTrack.keysByTick) {
                    bool const  selected  = ctx.selection.isTimeOfDayKeyframeSelected(keyTick);
                    int const   drawnTick = drawnTickForTodKey(keyTick, selected);
                    float const kx        = scale.xAt(static_cast<float>(drawnTick));
                    if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
                    float const ky =
                        timeOfDayToCurveY(static_cast<double>(key.timeOfDay), minTod, maxTod, plotTop, plotBottom);
                    float const radius    = selected ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const dx        = std::abs(mouse.x - kx);
                    float const dy        = std::abs(mouse.y - ky);
                    if (dx <= hitRadius + 4.0f && dy <= hitRadius + 5.0f) {
                        float const dist = std::hypot(dx, dy);
                        if (dist < bestDist) {
                            bestDist              = dist;
                            hoveredTodKeyTick     = keyTick;
                            hoveredTodKeyX        = kx;
                            hoveredTodKeyY        = ky;
                            hoveredTodKeyRadius   = radius;
                            hoveredTodKeySelected = selected;
                        }
                    }
                }
            }

            // 4) Keyframe hover tooltip and mouse interaction.
            bool const overTodKey = hoveredTodKeyTick.has_value();
            if (overTodKey) {
                if (mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mDraggingTimeOfDayKeyframeOriginTick < 0) {
                    if (auto const keyIt = timeOfDayTrack.keysByTick.find(*hoveredTodKeyTick);
                        keyIt != timeOfDayTrack.keysByTick.end()) {
                        std::string const tip = formatTick(*hoveredTodKeyTick) + " ("
                                              + std::to_string(*hoveredTodKeyTick) + "t) · "
                                              + std::to_string(keyIt->second.timeOfDay) + " ("
                                              + formatMinecraftClock(keyIt->second.timeOfDay) + ") · "
                                              + interpolationTypeLabel(keyIt->second.interpolationType);
                        widgets::hoverTooltip(tip.c_str());
                    }
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed              = true;
                    int const keyTick          = *hoveredTodKeyTick;
                    mTimeOfDayKeyframeMenuTick = keyTick;
                    mTimeOfDayKeyframeMenuGroup =
                        hoveredTodKeySelected && ctx.selection.selectedTimeOfDayKeyframes().size() > 1;
                    if (!mTimeOfDayKeyframeMenuGroup) {
                        ctx.selection.selectTimeOfDayKeyframe(keyTick);
                        ctx.commands.showSelectionInspector();
                    }
                    widgets::openAnchoredPopup(
                        "##timeline-time-of-day-keyframe-menu",
                        {hoveredTodKeyX - hoveredTodKeyRadius, hoveredTodKeyY - hoveredTodKeyRadius},
                        {hoveredTodKeyX + hoveredTodKeyRadius, hoveredTodKeyY + hoveredTodKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredTodKeyTick;
                    if (ImGui::GetIO().KeyCtrl && !trackLocked) {
                        std::vector<int> ticks = ctx.selection.selectedTimeOfDayKeyframes();
                        auto const       it    = std::ranges::find(ticks, keyTick);
                        if (it != ticks.end()) ticks.erase(it);
                        else ticks.push_back(keyTick);
                        if (ticks.empty()) {
                            ctx.selection.clear();
                        } else if (ticks.size() == 1) {
                            ctx.selection.selectTimeOfDayKeyframe(ticks.front());
                            ctx.commands.showSelectionInspector();
                        } else {
                            ctx.selection.selectTimeOfDayKeyframes(std::move(ticks));
                            ctx.commands.showSelectionInspector();
                        }
                    } else if (hoveredTodKeySelected && ctx.selection.selectedTimeOfDayKeyframes().size() > 1
                               && !trackLocked) {
                        mTimeOfDayGroupDrag                   = true;
                        mTimeOfDayGroupDragDelta              = 0;
                        mDraggingTimeOfDayKeyframeOriginTick  = keyTick;
                        mDraggingTimeOfDayKeyframeStartMouseX = mouse.x;
                        mDraggingTimeOfDayKeyframeTick        = keyTick;
                        mDraggingTimeOfDayKeyframeMoved       = false;
                    } else {
                        ctx.selection.selectTimeOfDayKeyframe(keyTick);
                        ctx.commands.showSelectionInspector();
                        if (trackLocked) {
                            submitSeek(ctx, keyTick);
                        } else {
                            mDraggingTimeOfDayKeyframeOriginTick  = keyTick;
                            mDraggingTimeOfDayKeyframeStartMouseX = mouse.x;
                            mDraggingTimeOfDayKeyframeTick        = keyTick;
                            mDraggingTimeOfDayKeyframeMoved       = false;
                        }
                    }
                }
            }

            // 5) Pen preview / Ctrl+Click / Alt+Drag box select / double-click / context menu / seek.
            bool const penMode = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen =
                mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
            bool const altBoxSelect       = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
            auto const startTodBoxPending = [&](bool penAdd, int penTick) {
                mBoxPending          = true;
                mBoxSelecting        = false;
                mBoxAdditive         = ImGui::GetIO().KeyCtrl;
                mBoxStart            = mouse;
                mBoxClickTimeOfDay   = true;
                mBoxClickWeather     = false;
                mPenPendingAdd       = penAdd;
                mPenPendingTimeOfDay = penAdd;
                mPenPendingWeather   = false;
                mPenPendingTick      = penTick;
                mBoxClickCameraId.clear();
                mBoxClickClipId.clear();
                mBoxClickKeyTick = -1;
            };

            std::optional<int> penPreviewTick;
            if (mouseInRow && !overTodKey && !trackLocked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick = std::clamp(penTick, 0, state.totalTicks);
                if (!timeOfDayTrack.keysByTick.contains(penTick)) penPreviewTick = penTick;
            }
            if (penPreviewTick.has_value()) {
                std::optional<double> previewVal;
                if (!evalTrack->keysByTick.empty()) {
                    previewVal = keyframe::evaluateTimeOfDayAt(*evalTrack, static_cast<double>(*penPreviewTick));
                } else {
                    previewVal = keyframe::resolveEffectiveTimeOfDay(*project, static_cast<double>(*penPreviewTick));
                }
                double const previewTod = previewVal ? *previewVal : 6000.0;
                float const  penX       = scale.xAt(static_cast<float>(*penPreviewTick));
                float const  penY       = timeOfDayToCurveY(previewTod, minTod, maxTod, plotTop, plotBottom);
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    penY,
                    keyRadius,
                    theme::withAlpha(kTimeOfDayAccent, 0x88),
                    theme::withAlpha(theme::kKeyframeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (penMode) {
                        startTodBoxPending(true, *penPreviewTick);
                    } else {
                        addTimeOfDayKeyframeAt(ctx, *penPreviewTick);
                    }
                }
            } else if (mouseInRow && (!overTodKey || mTool == TimelineTool::BoxSelect) && !clickConsumed) {
                if (!overTodKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) tick = snapTick(tick);
                    mTimeOfDayLaneMenuTick = tick;
                    float const anchorX    = scale.xAt(static_cast<float>(tick));
                    ctx.selection.selectTimeOfDayTrack();
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup("##timeline-time-of-day-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (!overTodKey && !trackLocked && mTool == TimelineTool::Select
                           && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (shiftSnap) {
                        addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
                    } else if (mSnapEnabled) {
                        addTick = snapTick(addTick);
                    }
                    addTick = std::clamp(addTick, 0, state.totalTicks);
                    if (!timeOfDayTrack.keysByTick.contains(addTick)) {
                        clickConsumed = true;
                        addTimeOfDayKeyframeAt(ctx, addTick);
                    }
                } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (penMode || altBoxSelect || mTool == TimelineTool::Select || mTool == TimelineTool::BoxSelect) {
                        startTodBoxPending(false, -1);
                    } else {
                        ctx.selection.selectTimeOfDayTrack();
                        ctx.commands.showSelectionInspector();
                        submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                    }
                }
            }

            // 6) Draw time-of-day keyframe diamond nodes on top of the curve.
            for (auto const& [keyTick, key] : timeOfDayTrack.keysByTick) {
                bool const selected = ctx.selection.isTimeOfDayKeyframeSelected(keyTick);
                bool const dragging = (mTimeOfDayGroupDrag && selected)
                                   || (!mTimeOfDayGroupDrag && mDraggingTimeOfDayKeyframeOriginTick == keyTick);
                int const   drawnTick = drawnTickForTodKey(keyTick, selected);
                float const kx        = scale.xAt(static_cast<float>(drawnTick));
                if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
                float const ky =
                    timeOfDayToCurveY(static_cast<double>(key.timeOfDay), minTod, maxTod, plotTop, plotBottom);
                bool const inBox = mBoxSelecting && !trackLocked && boxContains(kx, ky);
                if (inBox) timeOfDayBoxHits.push_back(keyTick);
                bool const  hovered = hoveredTodKeyTick && *hoveredTodKeyTick == keyTick;
                bool const  lit     = selected || dragging || inBox;
                float const radius  = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
                ImU32 const fill =
                    lit ? theme::kKeyframeSelected : (trackEnabled ? kTimeOfDayKeyFill : theme::kKeyframeDisabled);
                ImU32 const outline = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
                drawKeyframeDiamond(drawList, kx, ky, radius, fill, outline);
            }
        } else if (row.kind == TrackRowKind::Weather) {
            auto const& weatherTrack = project->weatherTrack;
            bool const  trackEnabled = weatherTrack.enabled;
            bool const  trackLocked  = weatherTrack.locked;
            float const bandTop      = blockTop + 3.0f * uiScale;
            float const bandBot      = blockBot - 3.0f * uiScale;
            float const bandCenterY  = (bandTop + bandBot) * 0.5f;
            float const bandRounding = 3.0f * uiScale;
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            auto const drawnTickForWeatherKey = [&](int keyTick, bool selected) {
                if (mWeatherGroupDrag && selected) return keyTick + mWeatherGroupDragDelta;
                if (!mWeatherGroupDrag && mDraggingWeatherKeyframeOriginTick == keyTick) {
                    return mDraggingWeatherKeyframeTick;
                }
                return keyTick;
            };

            state::editing::model::WeatherTrack const* activeTrack = &weatherTrack;
            state::editing::model::WeatherTrack        dragPreviewTrack;
            if (mWeatherGroupDrag && mWeatherGroupDragDelta != 0) {
                dragPreviewTrack = weatherTrack;
                std::vector<std::pair<int, state::editing::model::WeatherKeyframe>> movedKeys;
                for (int const tick : ctx.selection.selectedWeatherKeyframes()) {
                    if (auto node = dragPreviewTrack.keysByTick.extract(tick); !node.empty()) {
                        movedKeys.emplace_back(tick + mWeatherGroupDragDelta, std::move(node.mapped()));
                    }
                }
                for (auto& [tick, key] : movedKeys) {
                    dragPreviewTrack.keysByTick.emplace(tick, std::move(key));
                }
                activeTrack = &dragPreviewTrack;
            } else if (!mWeatherGroupDrag && mDraggingWeatherKeyframeOriginTick >= 0
                       && mDraggingWeatherKeyframeTick >= 0
                       && mDraggingWeatherKeyframeTick != mDraggingWeatherKeyframeOriginTick) {
                if (auto const it = weatherTrack.keysByTick.find(mDraggingWeatherKeyframeOriginTick);
                    it != weatherTrack.keysByTick.end()) {
                    dragPreviewTrack = weatherTrack;
                    auto movedKey    = it->second;
                    dragPreviewTrack.keysByTick.erase(mDraggingWeatherKeyframeOriginTick);
                    dragPreviewTrack.keysByTick.emplace(mDraggingWeatherKeyframeTick, std::move(movedKey));
                    activeTrack = &dragPreviewTrack;
                }
            }

            // 1) Subtle dashed horizontal baseline representing inherited scene/recorded weather before first keyframe.
            drawDashedHorizontalLine(
                drawList,
                layout.canvasLeft,
                layout.fullMax.x,
                bandCenterY,
                theme::withAlpha(theme::kTextDim, trackEnabled ? 0x48 : 0x28),
                5.0f * uiScale,
                4.0f * uiScale,
                1.0f
            );

            // 2) Colored weather segment bands with mode icon and localized label.
            float const   labelFontSize = std::max(8.5f, std::round(metrics::font() * 0.58f));
            ImFont* const labelFont     = ImGui::GetFont();
            float const   iconSize      = std::max(10.0f, std::round(metrics::font() * 0.72f));
            for (auto it = activeTrack->keysByTick.begin(); it != activeTrack->keysByTick.end(); ++it) {
                int const  startTick = it->first;
                auto const next      = std::next(it);
                int const  endTick =
                    next != activeTrack->keysByTick.end() ? next->first : std::max(project->totalTicks, startTick);
                float const rawX0 = scale.xAt(static_cast<float>(startTick));
                float const rawX1 = scale.xAt(static_cast<float>(endTick));
                float const x0    = std::max(layout.canvasLeft, rawX0);
                float const x1    = std::min(layout.fullMax.x, rawX1);
                if (x1 <= x0) continue;

                ImU32 const modeCol  = trackEnabled ? weatherModeColor(it->second.weather) : theme::kTrackDisabled;
                ImU32 const spanFill = theme::withAlpha(modeCol, trackEnabled ? 0x42 : 0x22);
                ImU32 const spanEdge = theme::withAlpha(modeCol, trackEnabled ? 0xb8 : 0x68);
                drawList->AddRectFilled({x0, bandTop}, {x1, bandBot}, spanFill, bandRounding);
                drawList->AddRect({x0, bandTop}, {x1, bandBot}, spanEdge, bandRounding, 0, 1.0f);

                float const contentLeft  = std::max(x0 + 5.0f * uiScale, rawX0 + keyRadius + 5.0f * uiScale);
                float const contentRight = x1 - 4.0f * uiScale;
                if (contentRight - contentLeft >= 36.0f * uiScale) {
                    drawList->PushClipRect({contentLeft, bandTop}, {contentRight, bandBot}, true);
                    ImU32 const iconCol = trackEnabled ? lerpColor(modeCol, theme::kText, 0.35f) : theme::kTextDim;
                    drawCompactIconAtCentre(
                        drawList,
                        weatherModeIcon(it->second.weather),
                        {contentLeft + iconSize * 0.5f, bandCenterY},
                        iconSize,
                        iconCol
                    );
                    float const textX = contentLeft + iconSize + 4.0f * uiScale;
                    if (contentRight - textX >= 8.0f * uiScale) {
                        std::string const modeText = weatherModeLabel(it->second.weather);
                        std::string const elided =
                            elideTextToWidth(labelFont, labelFontSize, modeText, contentRight - textX);
                        if (!elided.empty()) {
                            ImVec2 const textSize =
                                labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, elided.c_str());
                            float const ty = std::floor(bandCenterY - textSize.y * 0.5f + 0.5f);
                            drawList->AddText(
                                labelFont,
                                labelFontSize,
                                {textX, ty},
                                trackEnabled ? theme::kText : theme::kTextDim,
                                elided.c_str()
                            );
                        }
                    }
                    drawList->PopClipRect();
                }
            }

            // 3) Hit-test weather keyframes on this lane.
            std::optional<int> hoveredWeatherKeyTick;
            float              hoveredWeatherKeyX        = 0.0f;
            float              hoveredWeatherKeyRadius   = keyRadius;
            bool               hoveredWeatherKeySelected = false;
            if (mouseInRow && mTool != TimelineTool::Razor) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, _] : weatherTrack.keysByTick) {
                    bool const  selected  = ctx.selection.isWeatherKeyframeSelected(keyTick);
                    int const   drawnTick = drawnTickForWeatherKey(keyTick, selected);
                    float const kx        = scale.xAt(static_cast<float>(drawnTick));
                    if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
                    float const radius    = selected ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const dx        = std::abs(mouse.x - kx);
                    float const dy        = std::abs(mouse.y - bandCenterY);
                    if (dx <= hitRadius + 4.0f && dy <= hitRadius + 5.0f) {
                        float const dist = std::hypot(dx, dy);
                        if (dist < bestDist) {
                            bestDist                  = dist;
                            hoveredWeatherKeyTick     = keyTick;
                            hoveredWeatherKeyX        = kx;
                            hoveredWeatherKeyRadius   = radius;
                            hoveredWeatherKeySelected = selected;
                        }
                    }
                }
            }

            // 4) Keyframe hover tooltip and mouse interaction.
            bool const overWeatherKey = hoveredWeatherKeyTick.has_value();
            if (overWeatherKey) {
                if (mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mDraggingWeatherKeyframeOriginTick < 0) {
                    if (auto const keyIt = weatherTrack.keysByTick.find(*hoveredWeatherKeyTick);
                        keyIt != weatherTrack.keysByTick.end()) {
                        std::string const tip =
                            formatTick(*hoveredWeatherKeyTick) + " · " + weatherModeLabel(keyIt->second.weather);
                        widgets::hoverTooltip(tip.c_str());
                    }
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed            = true;
                    int const keyTick        = *hoveredWeatherKeyTick;
                    mWeatherKeyframeMenuTick = keyTick;
                    mWeatherKeyframeMenuGroup =
                        hoveredWeatherKeySelected && ctx.selection.selectedWeatherKeyframes().size() > 1;
                    if (!mWeatherKeyframeMenuGroup) {
                        ctx.selection.selectWeatherKeyframe(keyTick);
                        ctx.commands.showSelectionInspector();
                    }
                    widgets::openAnchoredPopup(
                        "##weather-keyframe-menu",
                        {hoveredWeatherKeyX - hoveredWeatherKeyRadius, bandCenterY - hoveredWeatherKeyRadius},
                        {hoveredWeatherKeyX + hoveredWeatherKeyRadius, bandCenterY + hoveredWeatherKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredWeatherKeyTick;
                    if (ImGui::GetIO().KeyShift && !trackLocked) {
                        if (auto const anchor = ctx.selection.selectedWeatherKeyframe()) {
                            int const        lo = std::min(*anchor, keyTick);
                            int const        hi = std::max(*anchor, keyTick);
                            std::vector<int> ticks;
                            for (auto const& [t, _] : weatherTrack.keysByTick) {
                                if (t >= lo && t <= hi) ticks.push_back(t);
                            }
                            if (ticks.size() <= 1) ctx.selection.selectWeatherKeyframe(keyTick);
                            else ctx.selection.selectWeatherKeyframes(std::move(ticks));
                        } else {
                            ctx.selection.selectWeatherKeyframe(keyTick);
                        }
                        ctx.commands.showSelectionInspector();
                    } else if (ImGui::GetIO().KeyCtrl && !trackLocked) {
                        std::vector<int> ticks = ctx.selection.selectedWeatherKeyframes();
                        auto const       it    = std::ranges::find(ticks, keyTick);
                        if (it != ticks.end()) ticks.erase(it);
                        else ticks.push_back(keyTick);
                        if (ticks.empty()) {
                            ctx.selection.clear();
                        } else if (ticks.size() == 1) {
                            ctx.selection.selectWeatherKeyframe(ticks.front());
                            ctx.commands.showSelectionInspector();
                        } else {
                            ctx.selection.selectWeatherKeyframes(std::move(ticks));
                            ctx.commands.showSelectionInspector();
                        }
                    } else if (hoveredWeatherKeySelected && ctx.selection.selectedWeatherKeyframes().size() > 1
                               && !trackLocked) {
                        mWeatherGroupDrag                   = true;
                        mWeatherGroupDragDelta              = 0;
                        mDraggingWeatherKeyframeOriginTick  = keyTick;
                        mDraggingWeatherKeyframeStartMouseX = mouse.x;
                        mDraggingWeatherKeyframeTick        = keyTick;
                        mDraggingWeatherKeyframeMoved       = false;
                    } else {
                        ctx.selection.selectWeatherKeyframe(keyTick);
                        ctx.commands.showSelectionInspector();
                        if (trackLocked) {
                            submitSeek(ctx, keyTick);
                        } else {
                            mDraggingWeatherKeyframeOriginTick  = keyTick;
                            mDraggingWeatherKeyframeStartMouseX = mouse.x;
                            mDraggingWeatherKeyframeTick        = keyTick;
                            mDraggingWeatherKeyframeMoved       = false;
                        }
                    }
                }
            }

            // 5) Pen preview / Ctrl+Click / Alt+Drag box select / double-click / context menu / seek.
            bool const penMode = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen =
                mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
            bool const altBoxSelect           = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
            auto const startWeatherBoxPending = [&](bool penAdd, int penTick) {
                mBoxPending          = true;
                mBoxSelecting        = false;
                mBoxAdditive         = ImGui::GetIO().KeyCtrl;
                mBoxStart            = mouse;
                mBoxClickTimeOfDay   = false;
                mBoxClickWeather     = true;
                mPenPendingAdd       = penAdd;
                mPenPendingTimeOfDay = false;
                mPenPendingWeather   = penAdd;
                mPenPendingTick      = penTick;
                mBoxClickCameraId.clear();
            };

            std::optional<int> penPreviewTick;
            if (mouseInRow && !overWeatherKey && !trackLocked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick = std::clamp(penTick, 0, state.totalTicks);
                if (!weatherTrack.keysByTick.contains(penTick)) penPreviewTick = penTick;
            }
            if (penPreviewTick.has_value()) {
                float const penX = scale.xAt(static_cast<float>(*penPreviewTick));
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    bandCenterY,
                    keyRadius,
                    theme::withAlpha(kWeatherAccent, 0x88),
                    theme::withAlpha(theme::kKeyframeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (penMode) {
                        startWeatherBoxPending(true, *penPreviewTick);
                    } else {
                        addWeatherKeyframeAt(ctx, *penPreviewTick);
                    }
                }
            } else if (mouseInRow && (!overWeatherKey || mTool == TimelineTool::BoxSelect) && !clickConsumed) {
                if (!overWeatherKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) tick = snapTick(tick);
                    mWeatherLaneMenuTick = tick;
                    float const anchorX  = scale.xAt(static_cast<float>(tick));
                    ctx.selection.selectWeatherTrack();
                    ctx.commands.showSelectionInspector();
                    widgets::openAnchoredPopup("##weather-lane-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (!overWeatherKey && !trackLocked && mTool == TimelineTool::Select
                           && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (shiftSnap) {
                        addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
                    } else if (mSnapEnabled) {
                        addTick = snapTick(addTick);
                    }
                    addTick = std::clamp(addTick, 0, state.totalTicks);
                    if (!weatherTrack.keysByTick.contains(addTick)) {
                        clickConsumed = true;
                        addWeatherKeyframeAt(ctx, addTick);
                    }
                } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (penMode || altBoxSelect || mTool == TimelineTool::Select || mTool == TimelineTool::BoxSelect) {
                        startWeatherBoxPending(false, -1);
                    } else {
                        ctx.selection.selectWeatherTrack();
                        ctx.commands.showSelectionInspector();
                        submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                    }
                }
            }

            // 6) Draw weather keyframe diamond nodes on top of the spans.
            for (auto const& [keyTick, key] : weatherTrack.keysByTick) {
                bool const selected = ctx.selection.isWeatherKeyframeSelected(keyTick);
                bool const dragging = (mWeatherGroupDrag && selected)
                                   || (!mWeatherGroupDrag && mDraggingWeatherKeyframeOriginTick == keyTick);
                int const   drawnTick = drawnTickForWeatherKey(keyTick, selected);
                float const kx        = scale.xAt(static_cast<float>(drawnTick));
                if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
                bool const inBox = mBoxSelecting && !trackLocked && boxContains(kx, bandCenterY);
                if (inBox) weatherBoxHits.push_back(keyTick);
                bool const  hovered = hoveredWeatherKeyTick && *hoveredWeatherKeyTick == keyTick;
                bool const  lit     = selected || dragging || inBox;
                float const radius  = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
                ImU32 const modeCol = weatherModeColor(key.weather);
                ImU32 const fill    = lit ? theme::kSelected : (trackEnabled ? modeCol : theme::kKeyframeDisabled);
                ImU32 const outline = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
                if (hovered) {
                    ImU32 const glowCol = lit ? theme::kSelected : modeCol;
                    drawKeyframeDiamond(
                        drawList,
                        kx,
                        bandCenterY,
                        radius + 2.5f * uiScale,
                        theme::withAlpha(glowCol, 0x44),
                        theme::withAlpha(glowCol, 0x90)
                    );
                }
                drawKeyframeDiamond(drawList, kx, bandCenterY, radius, fill, outline);
            }
        } else if (row.kind == TrackRowKind::Audio) {
            auto const* audioTrack = state::editing::ClipOps::findAudioTrack(*project, row.id);
            if (audioTrack) {
                bool const trackEnabled = audioTrack->enabled;
                bool const trackMuted   = audioTrack->muted;
                bool const trackLocked  = audioTrack->locked;
                bool const mouseInRow =
                    allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);
                auto const    selectedAudioClip = ctx.selection.selectedAudioClip();
                float const   rounding          = 4.0f * uiScale;
                float const   midY              = (blockTop + blockBot) * 0.5f;
                float const   waveHalfH         = std::max(2.0f, (blockBot - blockTop) * 0.5f - 2.0f * uiScale);
                float const   stepX             = std::max(2.0f, 2.0f * uiScale);
                float const   barW              = std::max(1.0f, stepX - 0.5f * uiScale);
                ImFont* const font              = ImGui::GetFont();

                state::editing::model::AudioClip const*                   hoveredAudioClip = nullptr;
                float                                                     hoveredAudioX0   = 0.0f;
                float                                                     hoveredAudioX1   = 0.0f;
                std::shared_ptr<audio::external::DecodedAudioAsset const> hoveredAsset;
                double                                                    hoveredEffDur   = 0.0;
                double                                                    hoveredStartSec = 0.0;
                double                                                    hoveredEndSec   = 0.0;

                for (auto const& clip : audioTrack->clips) {
                    bool const draggingThis =
                        mDraggingAudioTrackId == audioTrack->id && mDraggingAudioClipId == clip.id;
                    int const    drawnStartTick = draggingThis ? mDraggingAudioDraftTick : clip.startTick;
                    auto const   asset          = audio::external::getOrRequestAudioAsset(clip.filePath);
                    double const effectiveDur =
                        std::max(0.0, audio::external::effectiveAudioClipDurationSeconds(clip, asset.get()));
                    double const startOutSec =
                        audioTimeMapping
                            ? (audioTimeMapping->unscaledTicksAt(static_cast<long double>(drawnStartTick)) / 20.0)
                            : (static_cast<double>(drawnStartTick) / 20.0);
                    double const endOutSec = startOutSec + effectiveDur;
                    double const endReplayTick =
                        audioTimeMapping
                            ? audioTimeMapping->replayTickForUnscaled(static_cast<long double>(endOutSec * 20.0))
                            : (static_cast<double>(drawnStartTick) + effectiveDur * 20.0);

                    float const rawX0 = scale.xAt(static_cast<float>(drawnStartTick));
                    float const rawX1 = std::max(rawX0 + 24.0f * uiScale, scale.xAt(static_cast<float>(endReplayTick)));
                    float const x0    = std::max(layout.canvasLeft, rawX0);
                    float const x1    = std::min(layout.fullMax.x, rawX1);
                    if (x1 <= x0) continue;

                    bool const clipSelected = selectedAudioClip && selectedAudioClip->trackId == audioTrack->id
                                           && selectedAudioClip->clipId == clip.id;
                    bool const isFailed   = asset && asset->state == audio::external::AudioLoadState::Failed;
                    bool const isPending  = !asset || asset->state == audio::external::AudioLoadState::Pending;
                    bool const isReady    = asset && asset->state == audio::external::AudioLoadState::Ready;
                    bool const activeClip = trackEnabled && !trackMuted && !clip.muted;

                    ImU32 const baseTint  = activeClip ? kAudioAccent : theme::kTrackDisabled;
                    int const   fillAlpha = activeClip ? (clipSelected ? 0x5c : 0x42) : (clipSelected ? 0x48 : 0x2e);
                    drawList->AddRectFilled(
                        {x0, blockTop},
                        {x1, blockBot},
                        theme::withAlpha(baseTint, fillAlpha),
                        rounding
                    );

                    if (isReady && !asset->peakEnvelope.empty() && effectiveDur > 0.0) {
                        drawList->AddLine(
                            {x0 + 1.0f, midY},
                            {x1 - 1.0f, midY},
                            theme::withAlpha(baseTint, activeClip ? 0x55 : 0x30),
                            1.0f
                        );
                        float const waveX0 = std::max(x0 + 1.0f, layout.canvasLeft);
                        float const waveX1 = std::min(x1 - 1.0f, layout.fullMax.x);
                        float const trackVol =
                            std::isfinite(audioTrack->volume) ? std::max(0.0f, audioTrack->volume) : 1.0f;
                        float const  clipVol  = std::isfinite(clip.volume) ? std::max(0.0f, clip.volume) : 1.0f;
                        float const  volScale = std::clamp(clipVol * trackVol, 0.25f, 1.5f);
                        double const trimStart =
                            std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
                        ImU32 const waveCol     = theme::withAlpha(baseTint, activeClip ? 0xb8 : 0x50);
                        float const maxBarHalfH = waveHalfH * 0.92f;
                        for (float bx = waveX0; bx < waveX1; bx += stepX) {
                            float const  bxEnd = std::min(bx + barW, waveX1);
                            double const t0    = static_cast<double>(scale.tickAtExact(bx));
                            double const t1    = static_cast<double>(scale.tickAtExact(bx + stepX));
                            double const outSec0 =
                                audioTimeMapping ? (audioTimeMapping->unscaledTicksAt(t0) / 20.0) : (t0 / 20.0);
                            double const outSec1 =
                                audioTimeMapping ? (audioTimeMapping->unscaledTicksAt(t1) / 20.0) : (t1 / 20.0);
                            if (outSec1 <= startOutSec || outSec0 >= endOutSec) continue;
                            double const  s0   = trimStart + std::max(0.0, outSec0 - startOutSec);
                            double const  s1   = trimStart + std::max(0.0, std::min(endOutSec, outSec1) - startOutSec);
                            uint8_t const peak = asset->samplePeakRange(s0, std::max(s0, s1));
                            float const   amp  = std::clamp((static_cast<float>(peak) / 255.0f) * volScale, 0.0f, 1.0f);
                            float const   barH = std::max(1.0f, amp * maxBarHalfH);
                            drawList->AddRectFilled({bx, midY - barH}, {bxEnd, midY + barH}, waveCol);
                        }
                    }

                    ImU32 const borderCol = isFailed
                                              ? kAudioErrorEdge
                                              : (clipSelected ? theme::kKeyframeSelected
                                                              : theme::withAlpha(baseTint, activeClip ? 0xc0 : 0x6c));
                    drawList->AddRect(
                        {x0, blockTop},
                        {x1, blockBot},
                        borderCol,
                        rounding,
                        0,
                        (clipSelected || isFailed) ? 1.5f : 1.0f
                    );

                    float rightEdge = x1 - 4.0f * uiScale;
                    if (isFailed && rightEdge - (x0 + 6.0f * uiScale) >= eyeIconSize + 6.0f * uiScale) {
                        drawCompactIconAtCentre(
                            drawList,
                            ICON_WARNING,
                            {rightEdge - eyeIconSize * 0.5f, cornerCenterY},
                            eyeIconSize,
                            kAudioErrorText
                        );
                        rightEdge -= eyeIconSize + 2.0f * uiScale;
                    }
                    if ((clip.muted || trackMuted)
                        && rightEdge - (x0 + 6.0f * uiScale) >= eyeIconSize + 6.0f * uiScale) {
                        drawCompactIconAtCentre(
                            drawList,
                            ICON_MUTE,
                            {rightEdge - eyeIconSize * 0.5f, cornerCenterY},
                            eyeIconSize,
                            theme::kWarning
                        );
                        rightEdge -= eyeIconSize + 2.0f * uiScale;
                    }

                    std::string displayName = clip.name;
                    if (displayName.empty() && !clip.filePath.empty()) {
                        auto const sep = clip.filePath.find_last_of("/\\");
                        displayName    = sep == std::string::npos ? clip.filePath : clip.filePath.substr(sep + 1);
                    }
                    if (isPending) {
                        displayName += " (" + "playback.refactorEditor.audio.statusLoading"_tr() + ")";
                    } else if (std::isfinite(clip.volume) && std::abs(clip.volume - 1.0f) >= 0.01f) {
                        char volBuf[24]{};
                        std::snprintf(
                            volBuf,
                            sizeof(volBuf),
                            " (%d%%)",
                            static_cast<int>(std::lround(clip.volume * 100.0f))
                        );
                        displayName += volBuf;
                    }
                    float const textX = x0 + 5.0f * uiScale;
                    if (!displayName.empty() && rightEdge > textX + 4.0f * uiScale) {
                        std::string const elided =
                            elideTextToWidth(font, cornerFontSize, displayName, rightEdge - textX);
                        if (!elided.empty()) {
                            float const  textY = std::floor(cornerCenterY - cornerFontSize * 0.5f + 0.5f);
                            ImVec4 const labelClip{textX, blockTop, rightEdge, blockBot};
                            ImU32 const  labelCol =
                                isFailed ? kAudioErrorText : (activeClip ? theme::kText : theme::kTextDim);
                            drawList->AddText(
                                font,
                                cornerFontSize,
                                {textX, textY},
                                labelCol,
                                elided.c_str(),
                                nullptr,
                                0.0f,
                                &labelClip
                            );
                        }
                    }

                    if (mouseInRow && contains({x0, blockTop}, {x1, blockBot}, mouse)) {
                        hoveredAudioClip = &clip;
                        hoveredAudioX0   = x0;
                        hoveredAudioX1   = x1;
                        hoveredAsset     = asset;
                        hoveredEffDur    = effectiveDur;
                        hoveredStartSec  = startOutSec;
                        hoveredEndSec    = endOutSec;
                    }
                }

                bool const altBoxSelect = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;
                if (hoveredAudioClip) {
                    if (mDraggingAudioClipId.empty()) {
                        if (!trackLocked && mTool != TimelineTool::BoxSelect) ImGui::SetMouseCursor(theme::kCursorGrab);
                        std::string baseName = hoveredAudioClip->filePath;
                        if (auto const sep = baseName.find_last_of("/\\"); sep != std::string::npos) {
                            baseName = baseName.substr(sep + 1);
                        }
                        std::string tip = hoveredAudioClip->name.empty() ? baseName : hoveredAudioClip->name;
                        if (!baseName.empty() && baseName != tip) tip += "\n" + baseName;
                        char timeBuf[128]{};
                        std::snprintf(
                            timeBuf,
                            sizeof(timeBuf),
                            "%s  (%.2fs -> %.2fs, %.2fs)",
                            formatTick(hoveredAudioClip->startTick).c_str(),
                            hoveredStartSec,
                            hoveredEndSec,
                            hoveredEffDur
                        );
                        tip += "\n" + std::string(timeBuf);
                        char volBuf[64]{};
                        std::snprintf(
                            volBuf,
                            sizeof(volBuf),
                            "%s: %d%%",
                            "playback.refactorEditor.audio.volume"_tr().c_str(),
                            static_cast<int>(std::lround(hoveredAudioClip->volume * 100.0f))
                        );
                        tip += "\n" + std::string(volBuf);
                        if (hoveredAudioClip->muted || trackMuted) {
                            tip += "  [" + "playback.refactorEditor.audio.muted"_tr() + "]";
                        }
                        if (!hoveredAsset || hoveredAsset->state == audio::external::AudioLoadState::Pending) {
                            tip += "\n" + "playback.refactorEditor.audio.statusLoading"_tr();
                        } else if (hoveredAsset->state == audio::external::AudioLoadState::Ready) {
                            tip += "\n" + "playback.refactorEditor.audio.statusReady"_tr(hoveredAsset->durationSeconds);
                        } else {
                            tip += "\n" + "playback.refactorEditor.audio.statusFailed"_tr();
                            if (!hoveredAsset->errorMessage.empty()) tip += ": " + hoveredAsset->errorMessage;
                        }
                        widgets::hoverTooltip(tip.c_str());
                    }

                    if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                        clickConsumed = true;
                        ctx.selection.selectAudioClip(audioTrack->id, hoveredAudioClip->id);
                        ctx.commands.showSelectionInspector();
                        mAudioClipMenuTrackId = audioTrack->id;
                        mAudioClipMenuClipId  = hoveredAudioClip->id;
                        widgets::openAnchoredPopup(
                            "##timeline-audio-clip-menu",
                            {hoveredAudioX0, blockTop},
                            {hoveredAudioX1, blockBot}
                        );
                    } else if (!clickConsumed && mTool != TimelineTool::BoxSelect && !altBoxSelect
                               && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        clickConsumed = true;
                        ctx.selection.selectAudioClip(audioTrack->id, hoveredAudioClip->id);
                        ctx.commands.showSelectionInspector();
                        if (!trackLocked) {
                            mDraggingAudioTrackId     = audioTrack->id;
                            mDraggingAudioClipId      = hoveredAudioClip->id;
                            mDraggingAudioStartMouseX = mouse.x;
                            mDraggingAudioOriginTick  = hoveredAudioClip->startTick;
                            mDraggingAudioDraftTick   = hoveredAudioClip->startTick;
                            mDraggingAudioMoved       = false;
                        } else {
                            submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                        }
                    }
                } else if (mouseInRow && !clickConsumed) {
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                        clickConsumed = true;
                        int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                        if (mSnapEnabled) tick = snapTick(tick);
                        mAudioTrackMenuId   = audioTrack->id;
                        mAudioLaneMenuTick  = tick;
                        float const anchorX = scale.xAt(static_cast<float>(tick));
                        ctx.selection.selectAudioTrack(audioTrack->id);
                        ctx.commands.showSelectionInspector();
                        widgets::openAnchoredPopup("##timeline-audio-menu", {anchorX, blockTop}, {anchorX, blockBot});
                    } else if (mTool != TimelineTool::BoxSelect && !altBoxSelect
                               && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        clickConsumed = true;
                        ctx.selection.selectAudioTrack(audioTrack->id);
                        ctx.commands.showSelectionInspector();
                        submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                    }
                }
            }
        } else if (row.kind == TrackRowKind::Camera && row.cameraIndex >= 0
                   && row.cameraIndex < static_cast<int>(project->cameras.size())) {
            auto const& camera     = project->cameras[row.cameraIndex];
            ImU32 const trackColor = theme::trackColor(row.cameraIndex);
            bool const  mouseInRow =
                allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

            auto const drawnTickForKey = [&](int keyTick, bool selected) {
                bool const dragging = mDraggingKeyframeCameraId == camera.id && mDraggingKeyframeStartTick == keyTick;
                if (mGroupDrag && selected) return keyTick + mGroupDragDelta;
                if (!mGroupDrag && dragging) return mDraggingKeyframeTick;
                return keyTick;
            };
            auto const startBoxPending = [&](std::string const& cameraId, bool penAdd, int penTick) {
                mBoxPending          = true;
                mBoxSelecting        = false;
                mBoxAdditive         = ImGui::GetIO().KeyCtrl;
                mBoxStart            = mouse;
                mBoxClickCameraId    = cameraId;
                mBoxClickClipId.clear();
                mBoxClickKeyTick     = -1;
                mBoxClickTimeOfDay   = false;
                mBoxClickWeather     = false;
                mPenPendingAdd       = penAdd;
                mPenPendingTimeOfDay = false;
                mPenPendingWeather   = false;
                mPenPendingTick      = penTick;
            };

            // Priority 1: existing keyframe hit-testing (checked first so keyframes always win over clips).
            std::optional<int> hoveredKeyTick;
            float              hoveredKeyX        = 0.0f;
            float              hoveredKeyRadius   = keyRadius;
            bool               hoveredKeySelected = false;
            if (mouseInRow) {
                float bestDist = std::numeric_limits<float>::max();
                for (auto const& [keyTick, key] : camera.keysByTick) {
                    bool const  selected  = ctx.selection.isKeyframeSelected(camera.id, keyTick);
                    int const   drawnTick = drawnTickForKey(keyTick, selected);
                    float const x         = scale.xAt(static_cast<float>(drawnTick));
                    if (x < layout.canvasLeft - keyHitRadius || x > layout.fullMax.x + keyHitRadius) continue;
                    float const radius    = selected ? keyRadius + 1.0f : keyRadius;
                    float const hitRadius = radius + keyHitExtra;
                    float const distX     = std::abs(mouse.x - x);
                    if (distX <= hitRadius + 4.0f && std::abs(mouse.y - keyCenterY) <= hitRadius + 5.0f
                        && distX < bestDist) {
                        bestDist           = distX;
                        hoveredKeyTick     = keyTick;
                        hoveredKeyX        = x;
                        hoveredKeyRadius   = radius;
                        hoveredKeySelected = selected;
                    }
                }
            }
            bool const overAnyKeyOnRow = hoveredKeyTick.has_value() && mTool != TimelineTool::Razor;
            if (hoveredKeyTick.has_value()) {
                if (mTool != TimelineTool::Razor && mTool != TimelineTool::BoxSelect) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                }
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed         = true;
                    int const keyTick     = *hoveredKeyTick;
                    mKeyframeMenuCameraId = camera.id;
                    mKeyframeMenuTick     = keyTick;
                    mKeyframeMenuTickEdit = keyTick;
                    // Right-clicking inside a multi-selection keeps it so the menu can act on the whole set.
                    mKeyframeMenuGroup = hoveredKeySelected && ctx.selection.keyframeCount() > 1;
                    if (!mKeyframeMenuGroup) {
                        ctx.selection.select(state::editing::model::SelectedKeyframe{camera.id, keyTick});
                        ctx.commands.showSelectionInspector();
                    }
                    widgets::openAnchoredPopup(
                        "##timeline-keyframe-menu",
                        {hoveredKeyX - hoveredKeyRadius, keyCenterY - hoveredKeyRadius},
                        {hoveredKeyX + hoveredKeyRadius, keyCenterY + hoveredKeyRadius}
                    );
                } else if (!clickConsumed && mTool != TimelineTool::Razor && mTool != TimelineTool::BoxSelect
                           && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed     = true;
                    int const keyTick = *hoveredKeyTick;
                    if (ImGui::GetIO().KeyCtrl && !camera.locked) {
                        ctx.selection.toggleKeyframe({camera.id, keyTick});
                        if (ctx.selection.hasSelection()) {
                            ctx.commands.showSelectionInspector();
                        }
                    } else if (hoveredKeySelected && ctx.selection.keyframeCount() > 1) {
                        // Grabbing a member of the set moves the set; a click without movement narrows to this key.
                        mGroupDrag                   = true;
                        mGroupDragDelta              = 0;
                        mDraggingKeyframeCameraId    = camera.id;
                        mDraggingKeyframeStartMouseX = mouse.x;
                        mDraggingKeyframeStartTick   = keyTick;
                        mDraggingKeyframeTick        = keyTick;
                        mDraggingKeyframeMoved       = false;
                    } else {
                        ctx.selection.select(state::editing::model::SelectedKeyframe{camera.id, keyTick});
                        ctx.commands.showSelectionInspector();
                        if (ctx.commands.isAutoPreviewEnabled()) {
                            EditorAction previewAction{EditorActionType::SetPreviewCamera};
                            previewAction.id = camera.id;
                            ctx.submitAction(std::move(previewAction));
                        }
                        if (camera.locked || !camera.enabled) {
                            submitSeek(ctx, keyTick);
                        } else {
                            mDraggingKeyframeCameraId    = camera.id;
                            mDraggingKeyframeStartMouseX = mouse.x;
                            mDraggingKeyframeStartTick   = keyTick;
                            mDraggingKeyframeTick        = keyTick;
                            mDraggingKeyframeMoved       = false;
                        }
                    }
                }
            }

            bool const penMode       = mTool == TimelineTool::Pen;
            bool const ctrlSelectPen = mTool == TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt
                                    && std::abs(mouse.y - keyCenterY) <= keyHitRadius + 6.0f;
            bool const altBoxSelect = mTool == TimelineTool::Select && ImGui::GetIO().KeyAlt;

            std::optional<int> penPreviewTick;
            if (mouseInRow && !overAnyKeyOnRow && !camera.locked && (penMode || ctrlSelectPen)) {
                int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                if (shiftSnap) {
                    penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
                } else if (mSnapEnabled) {
                    penTick = snapTick(penTick);
                }
                penTick        = std::clamp(penTick, 0, state.totalTicks);
                penPreviewTick = penTick;
            }

            // 1) Uncovered gaps across [0, state.totalTicks].
            if (state.totalTicks > 0) {
                std::vector<std::pair<int, int>> clipIntervals;
                clipIntervals.reserve(camera.clips.size());
                for (auto const& clip : camera.clips) {
                    bool const draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                    int const  cIn  = std::clamp(draggingThis ? mClipDragInTick : clip.inTick, 0, state.totalTicks);
                    int const  cOut = std::clamp(draggingThis ? mClipDragOutTick : clip.outTick, cIn, state.totalTicks);
                    if (cIn < cOut) clipIntervals.emplace_back(cIn, cOut);
                }
                std::ranges::sort(clipIntervals);

                auto const shadeGap = [&](int gapStart, int gapEnd) {
                    if (gapEnd <= gapStart) return;
                    float const gx0 = std::max(layout.canvasLeft, scale.xAt(static_cast<float>(gapStart)));
                    float const gx1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(gapEnd)));
                    if (gx1 <= gx0) return;
                    drawList->AddRectFilled({gx0, blockTop}, {gx1, blockBot}, IM_COL32(0, 0, 0, 0x1c));
                };
                int cursor = 0;
                for (auto const& [cIn, cOut] : clipIntervals) {
                    shadeGap(cursor, cIn);
                    cursor = std::max(cursor, cOut);
                }
                shadeGap(cursor, state.totalTicks);
            }

            // 2) Uniform single-piece rounded clip pills.
            float const                        seamGap              = 0.75f;
            state::editing::model::Clip const* hoveredClipPtr       = nullptr;
            float                              hoveredClipX0        = 0.0f;
            float                              hoveredClipX1        = 0.0f;
            bool                               hoveredClipEye       = false;
            bool                               hoveredClipLeftEdge  = false;
            bool                               hoveredClipRightEdge = false;
            {
                float const   rounding = 5.0f * uiScale;
                float const   eyeBox   = cornerH + 2.0f * uiScale;
                ImFont* const font     = ImGui::GetFont();
                auto const    clipDrawnRange = [&](state::editing::model::Clip const& c) {
                    bool const cDragging = mClipDragMode != 0 && mClipDragId == c.id;
                    return std::pair<int, int>{
                        cDragging ? mClipDragInTick : c.inTick,
                        cDragging ? mClipDragOutTick : c.outTick,
                    };
                };
                for (auto const& clip : camera.clips) {
                    bool const  draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                    int const   drawnIn      = draggingThis ? mClipDragInTick : clip.inTick;
                    int const   drawnOut     = draggingThis ? mClipDragOutTick : clip.outTick;
                    float const rawX0        = scale.xAt(static_cast<float>(drawnIn));
                    float const rawX1        = scale.xAt(static_cast<float>(drawnOut));
                    float const x0           = std::max(layout.canvasLeft, rawX0);
                    float const x1           = std::min(layout.fullMax.x, rawX1);
                    if (x1 <= x0) continue;

                    bool hasLeftSeam  = false;
                    bool hasRightSeam = false;
                    for (auto const& other : camera.clips) {
                        if (other.id == clip.id) continue;
                        auto const [otherIn, otherOut] = clipDrawnRange(other);
                        if (otherIn >= otherOut) continue;
                        if (otherOut == drawnIn) hasLeftSeam = true;
                        if (otherIn == drawnOut) hasRightSeam = true;
                    }
                    // Inset touching clip ends by half of a 1.5px dark groove so adjacent 1px borders never double-up.
                    float const drawX0 =
                        (hasLeftSeam && rawX0 >= layout.canvasLeft && (x1 - x0) > 6.0f * uiScale) ? (x0 + seamGap) : x0;
                    float const drawX1 =
                        (hasRightSeam && rawX1 <= layout.fullMax.x && (x1 - x0) > 6.0f * uiScale) ? (x1 - seamGap) : x1;

                    bool const clipSelected = selectedClip && selectedClip->clipId == clip.id;
                    bool const overClip =
                        mouseInRow && !overAnyKeyOnRow && contains({x0, blockTop}, {x1, blockBot}, mouse);
                    bool const exportOff = !clip.exportEnabled;
                    bool const showEye =
                        (x1 - x0) >= 44.0f * uiScale || (overClip && (x1 - x0) >= eyeBox + 6.0f * uiScale);
                    float const eyeX = x1 - eyeBox - 4.0f * uiScale;
                    bool const  overEye =
                        showEye && overClip && mTool == TimelineTool::Select && !penPreviewTick.has_value()
                        && !altBoxSelect
                        && contains({eyeX - 2.0f, blockTop}, {x1, blockTop + eyeBox + 3.0f * uiScale}, mouse);
                    float const edgeHitWidth = std::max(6.0f * uiScale, ctx.tokens.clipEdgeHandlePx);
                    float const handleReach  = std::min(edgeHitWidth, std::max(2.0f, (rawX1 - rawX0) * 0.25f));
                    bool const  overLeftEdge = mTool == TimelineTool::Select && overClip && !overEye
                                           && !penPreviewTick.has_value() && !altBoxSelect
                                           && std::abs(mouse.x - rawX0) <= handleReach;
                    bool const overRightEdge = mTool == TimelineTool::Select && overClip && !overEye
                                            && !penPreviewTick.has_value() && !altBoxSelect && !overLeftEdge
                                            && std::abs(mouse.x - rawX1) <= handleReach;

                    if (overClip && !hoveredClipPtr) {
                        hoveredClipPtr       = &clip;
                        hoveredClipX0        = x0;
                        hoveredClipX1        = x1;
                        hoveredClipEye       = overEye;
                        hoveredClipLeftEdge  = overLeftEdge;
                        hoveredClipRightEdge = overRightEdge;
                    }

                    bool const  activeClip = camera.enabled && clip.exportEnabled;
                    ImU32 const swatch     = activeClip ? trackColor : theme::kTrackDisabled;
                    int const   fillAlpha  = activeClip ? (clipSelected ? 0x82 : 0x64) : (clipSelected ? 0x64 : 0x46);
                    drawList->AddRectFilled(
                        {drawX0, blockTop},
                        {drawX1, blockBot},
                        theme::withAlpha(swatch, fillAlpha),
                        rounding
                    );
                    if (exportOff && drawX1 - drawX0 > 4.0f && blockBot - blockTop > 4.0f) {
                        drawDiagonalHatch(
                            drawList,
                            {drawX0 + 2.0f, blockTop + 2.0f},
                            {drawX1 - 2.0f, blockBot - 2.0f},
                            theme::withAlpha(theme::kTextDim, 0x30),
                            7.0f * uiScale
                        );
                    }
                    if (activeClip && drawX1 - drawX0 > rounding + 4.0f) {
                        drawList->AddLine(
                            {drawX0 + rounding * 0.5f, blockTop + 1.0f},
                            {drawX1 - rounding * 0.5f, blockTop + 1.0f},
                            IM_COL32(255, 255, 255, 0x1c),
                            1.0f
                        );
                    }
                    drawList->AddRect(
                        {drawX0, blockTop},
                        {drawX1, blockBot},
                        clipSelected ? theme::kSelected : theme::withAlpha(swatch, exportOff ? 0x68 : 0xc0),
                        rounding,
                        0,
                        clipSelected ? 1.75f : 1.0f
                    );

                    bool const touchSelected = ctx.tokens.isTouch() && clipSelected;
                    bool const showTrimGrips = (overClip || clipSelected || draggingThis)
                                            && mTool == TimelineTool::Select && rawX1 - rawX0 >= 12.0f * uiScale
                                            && !camera.locked && !clip.locked;
                    float const gripW =
                        touchSelected ? std::max(4.5f * uiScale, 4.0f * ctx.tokens.dpiScale) : 2.75f * uiScale;
                    float const gripInset = 2.5f * uiScale;
                    if (showTrimGrips) {
                        float const gripTop = blockTop + (touchSelected ? 3.5f * uiScale : 5.0f * uiScale);
                        float const gripBot = blockBot - (touchSelected ? 3.5f * uiScale : 5.0f * uiScale);
                        float const gripR   = 1.5f * uiScale;
                        if (gripBot > gripTop) {
                            int const idleAlpha = touchSelected ? 0xa8 : 0x70;
                            if (rawX0 >= layout.canvasLeft - 1.0f) {
                                ImU32 const leftCol = (overLeftEdge || (draggingThis && mClipDragMode == 1))
                                                        ? theme::kSelected
                                                        : theme::withAlpha(theme::kText, idleAlpha);
                                drawList->AddRectFilled(
                                    {rawX0 + gripInset, gripTop},
                                    {rawX0 + gripInset + gripW, gripBot},
                                    leftCol,
                                    gripR
                                );
                            }
                            if (rawX1 <= layout.fullMax.x + 1.0f) {
                                ImU32 const rightCol = (overRightEdge || (draggingThis && mClipDragMode == 2))
                                                         ? theme::kSelected
                                                         : theme::withAlpha(theme::kText, idleAlpha);
                                drawList->AddRectFilled(
                                    {rawX1 - gripInset - gripW, gripTop},
                                    {rawX1 - gripInset, gripBot},
                                    rightCol,
                                    gripR
                                );
                            }
                        }
                    }

                    if (showEye) {
                        ImU32 const eyeCol = overEye ? theme::kIconHighlight
                                                     : (clip.exportEnabled ? theme::kIconActive : theme::kTextDim);
                        drawCompactIconAtCentre(
                            drawList,
                            clip.exportEnabled ? ICON_EYE : ICON_HIDE,
                            {eyeX + eyeBox * 0.5f, cornerCenterY},
                            eyeIconSize,
                            eyeCol
                        );
                        if (overEye) {
                            widgets::hoverTooltip("playback.refactorEditor.timeline.toggleClipExport"_tr().c_str());
                        }
                    }

                    float rightEdge = showEye ? (eyeX - 3.0f * uiScale) : (x1 - 5.0f * uiScale);
                    if (clip.locked && rightEdge - (x0 + 6.0f * uiScale) >= eyeIconSize + 10.0f * uiScale) {
                        drawCompactIconAtCentre(
                            drawList,
                            ICON_LOCK,
                            {rightEdge - eyeIconSize * 0.5f, cornerCenterY},
                            eyeIconSize,
                            theme::kWarning
                        );
                        rightEdge -= eyeIconSize + 2.0f * uiScale;
                    }

                    float const borderInset      = clipSelected ? 1.5f : 0.75f;
                    bool const  shiftForLeftGrip = showTrimGrips && rawX0 >= layout.canvasLeft - 1.0f;
                    float const leftGripOffset =
                        touchSelected ? (gripInset + gripW + 2.0f * uiScale) : (6.5f * uiScale);
                    float const contentLeft = shiftForLeftGrip ? (x0 + leftGripOffset) : (x0 + borderInset);

                    if (exportOff && (x1 - x0) >= 84.0f * uiScale) {
                        std::string const skippedLabel = "playback.refactorEditor.timeline.clipExportSkipped"_tr();
                        float const       tagFontSize  = std::max(9.5f, std::round(cornerFontSize * 0.90f));
                        ImVec2 const      tagTextSize =
                            font->CalcTextSizeA(tagFontSize, FLT_MAX, 0.0f, skippedLabel.c_str());
                        float const tagPadX = 4.0f * uiScale;
                        float const tagW    = tagTextSize.x + tagPadX * 2.0f;
                        float const tagH    = cornerFontSize + 1.0f * uiScale;
                        if (rightEdge - contentLeft >= tagW + 6.0f * uiScale) {
                            float const tagX0  = rightEdge - tagW;
                            float const tagTop = cornerCenterY - tagH * 0.5f;
                            drawList->AddRectFilled(
                                {tagX0, tagTop},
                                {rightEdge, tagTop + tagH},
                                IM_COL32(0x16, 0x18, 0x1e, 0xd8),
                                3.0f * uiScale
                            );
                            drawList->AddRect(
                                {tagX0, tagTop},
                                {rightEdge, tagTop + tagH},
                                theme::withAlpha(theme::kTextDim, 0x60),
                                3.0f * uiScale,
                                0,
                                1.0f
                            );
                            drawList->AddText(
                                font,
                                tagFontSize,
                                {tagX0 + tagPadX, std::floor(cornerCenterY - tagTextSize.y * 0.5f + 0.5f)},
                                theme::kTextDim,
                                skippedLabel.c_str()
                            );
                        }
                    }
                }
            }

            // 2b) Clip cut seams and gaps: hit-test during marquee box selection and highlight selected cuts.
            if (state.totalTicks > 0) {
                auto const cuts = state::editing::ClipOps::collectCameraClipCuts(camera, state.totalTicks);
                for (auto const& cut : cuts) {
                    bool inBox = false;
                    if (mBoxSelecting && !camera.locked && blockBot >= boxMin.y && blockTop <= boxMax.y) {
                        if (cut.isSeam()) {
                            float const seamX = scale.xAt(static_cast<float>(cut.startTick));
                            inBox = seamX + 4.0f * uiScale >= boxMin.x && seamX - 4.0f * uiScale <= boxMax.x;
                        } else if (cut.isGap()) {
                            float const gx0 = scale.xAt(static_cast<float>(cut.startTick));
                            float const gx1 = scale.xAt(static_cast<float>(cut.endTick));
                            inBox           = gx1 >= boxMin.x && gx0 <= boxMax.x;
                        }
                    }
                    if (inBox) cutBoxHits.push_back(cut);
                    bool const selected =
                        inBox || ctx.selection.isClipCutSelected(camera.id, cut.startTick, cut.endTick);
                    if (cut.isSeam()) {
                        float const seamX       = scale.xAt(static_cast<float>(cut.startTick));
                        bool const  seamHovered = !selected && !camera.locked && mouseInRow && !overAnyKeyOnRow
                                              && (mTool == TimelineTool::BoxSelect || altBoxSelect)
                                              && std::abs(mouse.x - seamX) <= 6.0f * uiScale;
                        if ((selected || seamHovered) && blockBot > blockTop) {
                            float leftW  = 0.0f;
                            float rightW = 0.0f;
                            for (auto const& clip : camera.clips) {
                                bool const draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                                int const  cIn          = draggingThis ? mClipDragInTick : clip.inTick;
                                int const  cOut         = draggingThis ? mClipDragOutTick : clip.outTick;
                                if (cIn >= cOut) continue;
                                if (cOut == cut.startTick) {
                                    float const lx0 = std::max(layout.canvasLeft, scale.xAt(static_cast<float>(cIn)));
                                    float const lx1 = std::min(layout.fullMax.x, seamX);
                                    leftW           = std::max(leftW, lx1 - lx0);
                                } else if (cIn == cut.startTick) {
                                    float const rx0 = std::max(layout.canvasLeft, seamX);
                                    float const rx1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(cOut)));
                                    rightW          = std::max(rightW, rx1 - rx0);
                                }
                            }
                            constexpr float kPi        = std::numbers::pi_v<float>;
                            constexpr float kArcSpan   = 0.42f * kPi;
                            float const     r          = std::min(5.0f * uiScale, (blockBot - blockTop) * 0.5f);
                            float const     stroke     = (selected ? 1.75f : 1.35f) * uiScale;
                            float const     halfStroke = stroke * 0.5f;
                            float const     arcR       = std::max(1.0f, r - halfStroke);
                            ImU32 const     strokeCol =
                                selected ? theme::kSelected : theme::withAlpha(theme::kSelected, 0x88);
                            float const leftEdgeX  = seamX - (leftW > 6.0f * uiScale ? seamGap : 0.0f);
                            float const rightEdgeX = seamX + (rightW > 6.0f * uiScale ? seamGap : 0.0f);
                            float const cyTop      = blockTop + r;
                            float const cyBot      = blockBot - r;

                            if (rightEdgeX + r + 3.0f * uiScale >= layout.canvasLeft
                                && leftEdgeX - r - 3.0f * uiScale <= layout.fullMax.x) {
                                drawList
                                    ->PushClipRect({layout.canvasLeft, blockTop}, {layout.fullMax.x, blockBot}, true);
                                if (leftW >= 2.0f * uiScale) {
                                    float const cxL = leftEdgeX - r;
                                    drawList->PathClear();
                                    drawList->PathArcTo({cxL, cyTop}, arcR, -kArcSpan, 0.0f, 8);
                                    drawList->PathArcTo({cxL, cyBot}, arcR, 0.0f, kArcSpan, 8);
                                    drawList->PathStroke(strokeCol, 0, stroke);
                                }
                                if (rightW >= 2.0f * uiScale) {
                                    float const cxR = rightEdgeX + r;
                                    drawList->PathClear();
                                    drawList->PathArcTo({cxR, cyBot}, arcR, kPi - kArcSpan, kPi, 8);
                                    drawList->PathArcTo({cxR, cyTop}, arcR, kPi, kPi + kArcSpan, 8);
                                    drawList->PathStroke(strokeCol, 0, stroke);
                                }
                                drawList->PopClipRect();
                            }
                        }
                    } else if (selected && cut.isGap()) {
                        float const gx0 = std::max(layout.canvasLeft, scale.xAt(static_cast<float>(cut.startTick)));
                        float const gx1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(cut.endTick)));
                        if (gx1 > gx0) {
                            float const gapRounding = 4.0f * uiScale;
                            drawList->AddRectFilled(
                                {gx0, blockTop},
                                {gx1, blockBot},
                                theme::withAlpha(theme::kSelected, 0x38),
                                gapRounding
                            );
                            drawList
                                ->AddRect({gx0, blockTop}, {gx1, blockBot}, theme::kSelected, gapRounding, 0, 1.75f);
                        }
                    }
                }
            }

            // 3) 50% centered keyframe baseline & interpolation spans strictly clipped inside clips.
            {
                bool const  rowHoveredForKeyAdd = mouseInRow && !camera.locked && (penMode || ImGui::GetIO().KeyCtrl);
                ImU32 const baselineColor       = IM_COL32(255, 255, 255, rowHoveredForKeyAdd ? 0x64 : 0x28);
                for (auto const& clip : camera.clips) {
                    bool const  draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                    float const x0           = std::max(
                        layout.canvasLeft,
                        scale.xAt(static_cast<float>(draggingThis ? mClipDragInTick : clip.inTick))
                    );
                    float const x1 = std::min(
                        layout.fullMax.x,
                        scale.xAt(static_cast<float>(draggingThis ? mClipDragOutTick : clip.outTick))
                    );
                    if (x1 - x0 > 10.0f) {
                        drawDashedHorizontalLine(
                            drawList,
                            x0 + 5.0f,
                            x1 - 5.0f,
                            keyCenterY,
                            baselineColor,
                            4.0f * uiScale,
                            4.0f * uiScale,
                            1.0f
                        );
                    }
                }

                using Mode = state::editing::model::CameraKeyframeMode;
                for (auto it = camera.keysByTick.begin(); it != camera.keysByTick.end(); ++it) {
                    int const  t0      = it->first;
                    auto const nextIt  = std::next(it);
                    bool const hasNext = nextIt != camera.keysByTick.end();

                    ImU32 spanColor = trackColor;
                    int   spanEnd   = state.totalTicks;
                    bool  heldSpan  = false;

                    if (it->second.mode == Mode::Interpolated) {
                        int const dimEnd    = intervalEndForTick(t0);
                        spanEnd             = hasNext ? std::min(nextIt->first, dimEnd) : dimEnd;
                        bool const nextSame = hasNext && nextIt->second.mode == Mode::Interpolated
                                           && intervalEndForTick(nextIt->first) == dimEnd;
                        heldSpan = !nextSame
                                || it->second.interpolationType == state::editing::model::CameraInterpolationType::Hold;
                    } else if (it->second.mode == Mode::ThirdPerson && it->second.thirdPersonCustom) {
                        int const dimEnd    = intervalEndForTick(t0);
                        spanEnd             = hasNext ? nextIt->first : state.totalTicks;
                        spanColor           = theme::kKeyframeThirdPerson;
                        bool const nextSame = hasNext && nextIt->second.mode == Mode::ThirdPerson
                                           && nextIt->second.thirdPersonCustom
                                           && nextIt->second.subject == it->second.subject
                                           && nextIt->second.thirdPersonFollowRotation
                                                  == it->second.thirdPersonFollowRotation
                                           && intervalEndForTick(nextIt->first) == dimEnd;
                        heldSpan = !nextSame
                                || it->second.interpolationType == state::editing::model::CameraInterpolationType::Hold;
                    } else {
                        spanEnd   = hasNext ? nextIt->first : state.totalTicks;
                        spanColor = it->second.mode == Mode::FirstPerson ? theme::kKeyframeFirstPerson
                                                                         : theme::kKeyframeThirdPerson;
                        heldSpan  = it->second.mode == Mode::ThirdPerson;
                    }
                    if (spanEnd <= t0) continue;

                    float const rawSpanX0 = scale.xAt(static_cast<float>(t0));
                    float const rawSpanX1 = scale.xAt(static_cast<float>(spanEnd));
                    ImU32 const spanLineColor =
                        theme::withAlpha(spanColor, !camera.enabled ? 0x48 : (heldSpan ? 0x98 : 0xe4));

                    for (auto const& clip : camera.clips) {
                        bool const  draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                        float const clipX0 =
                            scale.xAt(static_cast<float>(draggingThis ? mClipDragInTick : clip.inTick));
                        float const clipX1 =
                            scale.xAt(static_cast<float>(draggingThis ? mClipDragOutTick : clip.outTick));
                        float const segX0 = std::max({layout.canvasLeft, rawSpanX0, clipX0 + 4.0f});
                        float const segX1 = std::min({layout.fullMax.x, rawSpanX1, clipX1 - 4.0f});
                        if (segX1 <= segX0) continue;

                        if (heldSpan) {
                            drawDashedHorizontalLine(
                                drawList,
                                segX0,
                                segX1,
                                keyCenterY,
                                spanLineColor,
                                4.0f * uiScale,
                                4.0f * uiScale,
                                1.25f
                            );
                        } else {
                            drawList->AddLine({segX0, keyCenterY}, {segX1, keyCenterY}, spanLineColor, 1.75f);
                        }
                    }
                }
            }

            // 4) Keyframe diamonds / squares / circles & below-keyframe perspective labels topmost on row.
            {
                struct BelowKeyLabel {
                    int         tick;
                    float       x0;
                    float       x1;
                    char const* text;
                    ImU32       color;
                    int         priority;
                    bool        lit;
                    bool        inActiveClip;
                };
                std::vector<BelowKeyLabel> belowLabels;
                ImFont* const              belowFont = ImGui::GetFont();
                using Mode                           = state::editing::model::CameraKeyframeMode;

                for (auto it = camera.keysByTick.begin(); it != camera.keysByTick.end(); ++it) {
                    int const   keyTick   = it->first;
                    auto const& key       = it->second;
                    bool const  selected  = ctx.selection.isKeyframeSelected(camera.id, keyTick);
                    int const   drawnTick = drawnTickForKey(keyTick, selected);
                    float const x         = scale.xAt(static_cast<float>(drawnTick));
                    if (x < layout.canvasLeft - keyRadius || x > layout.fullMax.x + keyRadius) continue;
                    bool const inBox = mBoxSelecting && !camera.locked && boxContains(x, keyCenterY);
                    if (inBox) boxHits.push_back({camera.id, keyTick});
                    bool const hold = key.interpolationType == state::editing::model::CameraInterpolationType::Hold;

                    bool const  lit       = selected || inBox;
                    float const radius    = lit ? keyRadius + 1.0f : keyRadius;
                    ImU32 const modeColor = key.mode == Mode::FirstPerson ? theme::kKeyframeFirstPerson
                                          : key.mode == Mode::ThirdPerson ? theme::kKeyframeThirdPerson
                                                                          : theme::kKeyframe;
                    bool const  inActiveClip =
                        state::editing::ClipOps::cameraHasActiveClipAt(camera, drawnTick, state.totalTicks, false);
                    ImU32 const baseColor = !camera.enabled ? theme::kKeyframeDisabled : modeColor;
                    ImU32       fill      = lit ? theme::kKeyframeSelected : baseColor;
                    ImU32       outline   = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
                    if (!inActiveClip && !lit) {
                        fill    = theme::withAlpha(baseColor, 0x36);
                        outline = theme::withAlpha(baseColor, 0x8c);
                    }
                    if (key.mode == Mode::Interpolated) {
                        if (hold) drawKeyframeSquare(drawList, x, keyCenterY, radius, fill, outline);
                        else drawKeyframeDiamond(drawList, x, keyCenterY, radius, fill, outline);
                    } else {
                        drawKeyframeCircle(
                            drawList,
                            x,
                            keyCenterY,
                            radius,
                            fill,
                            outline,
                            key.mode == Mode::ThirdPerson,
                            key.mode == Mode::ThirdPerson && key.thirdPersonCustom,
                            hold
                        );
                    }

                    char const* belowText     = nullptr;
                    ImU32       belowColor    = theme::kText;
                    int         labelPriority = 0;
                    if (key.mode == Mode::FirstPerson) {
                        belowText     = "1P";
                        belowColor    = theme::kKeyframeFirstPerson;
                        labelPriority = 2;
                    } else if (key.mode == Mode::ThirdPerson) {
                        belowText     = key.thirdPersonCustom ? "3P+" : "3P";
                        belowColor    = theme::kKeyframeThirdPerson;
                        labelPriority = 2;
                    } else if (key.lookAtEnabled) {
                        bool const samePrevAim = it != camera.keysByTick.begin()
                                              && std::prev(it)->second.mode == Mode::Interpolated
                                              && std::prev(it)->second.lookAtEnabled
                                              && std::prev(it)->second.lookAtTarget == key.lookAtTarget;
                        if (!samePrevAim) {
                            belowText     = "Aim";
                            belowColor    = theme::kKeyframe;
                            labelPriority = 2;
                        }
                    } else if (it != camera.keysByTick.begin() && std::prev(it)->second.mode != Mode::Interpolated) {
                        belowText     = "Free";
                        belowColor    = theme::kKeyframe;
                        labelPriority = 1;
                    }

                    if (belowText != nullptr) {
                        if (lit || (hoveredKeyTick && *hoveredKeyTick == keyTick)) {
                            labelPriority = 3;
                        }
                        ImVec2 const sz       = belowFont->CalcTextSizeA(belowFontSize, FLT_MAX, 0.0f, belowText);
                        float        lx0      = std::round(x - sz.x * 0.5f);
                        bool         fitsClip = true;
                        for (auto const& clip : camera.clips) {
                            bool const draggingThis = mClipDragMode != 0 && mClipDragId == clip.id;
                            int const  drawnIn      = draggingThis ? mClipDragInTick : clip.inTick;
                            int const  drawnOut     = draggingThis ? mClipDragOutTick : clip.outTick;
                            if (drawnIn <= drawnTick && drawnTick <= drawnOut) {
                                float const cx0 = scale.xAt(static_cast<float>(drawnIn));
                                float const cx1 = scale.xAt(static_cast<float>(drawnOut));
                                float const pad = 6.0f * uiScale;
                                if ((cx1 - cx0) < sz.x + pad * 2.0f) {
                                    fitsClip = false;
                                } else {
                                    lx0 = std::clamp(lx0, cx0 + pad, cx1 - pad - sz.x);
                                }
                                break;
                            }
                        }
                        float const lx1 = lx0 + sz.x;
                        if (fitsClip && lx0 >= layout.canvasLeft + 2.0f && lx1 <= layout.fullMax.x - 2.0f
                            && std::abs((lx0 + lx1) * 0.5f - x) <= sz.x + 6.0f * uiScale) {
                            belowLabels.push_back(
                                {keyTick, lx0, lx1, belowText, belowColor, labelPriority, lit, inActiveClip}
                            );
                        }
                    }
                }

                std::ranges::sort(belowLabels, [](BelowKeyLabel const& a, BelowKeyLabel const& b) {
                    return a.priority != b.priority ? a.priority > b.priority : a.tick < b.tick;
                });
                float const minGap     = 4.0f * uiScale;
                float const belowTextY = std::min(
                    blockBot - belowFontSize - 1.75f * uiScale,
                    std::floor(keyCenterY + keyRadius + 0.5f * uiScale)
                );
                std::vector<std::pair<float, float>> placed;
                placed.reserve(belowLabels.size());
                for (auto const& lbl : belowLabels) {
                    bool collides = false;
                    for (auto const& [px0, px1] : placed) {
                        if (!(lbl.x1 + minGap <= px0 || lbl.x0 >= px1 + minGap)) {
                            collides = true;
                            break;
                        }
                    }
                    if (collides) continue;
                    placed.emplace_back(lbl.x0, lbl.x1);
                    ImU32 const shadowCol = IM_COL32(0x10, 0x12, 0x18, (lbl.inActiveClip || lbl.lit) ? 0xd8 : 0x60);
                    ImU32 const textCol =
                        lbl.lit
                            ? theme::kKeyframeSelected
                            : (!camera.enabled ? theme::kTextDim
                                               : (lbl.inActiveClip ? lbl.color : theme::withAlpha(lbl.color, 0x68)));
                    drawList
                        ->AddText(belowFont, belowFontSize, {lbl.x0 + 0.75f, belowTextY + 0.75f}, shadowCol, lbl.text);
                    drawList->AddText(belowFont, belowFontSize, {lbl.x0, belowTextY}, textCol, lbl.text);
                }
            }

            // Priority 2: Razor tool cuts unlocked clips across the full row height.
            if (mouseInRow && !overAnyKeyOnRow && mTool == TimelineTool::Razor && hoveredClipPtr && !camera.locked
                && !hoveredClipPtr->locked && hoveredClipPtr->outTick - hoveredClipPtr->inTick >= 2) {
                int cutTick = scale.tickAt(mouse.x);
                if (shiftSnap) {
                    cutTick =
                        snapToEditPoints(ctx, cutTick, scale.pixelsPerTick, true, true, {}, {}, hoveredClipPtr->id);
                } else if (mSnapEnabled) {
                    cutTick = snapTick(cutTick);
                }
                cutTick          = std::clamp(cutTick, hoveredClipPtr->inTick + 1, hoveredClipPtr->outTick - 1);
                float const cutX = scale.xAt(static_cast<float>(cutTick));
                drawList->AddLine({cutX, blockTop}, {cutX, blockBot}, theme::kWarning, 2.0f);
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    ctx.selection.select(state::editing::model::SelectedClip{hoveredClipPtr->id});
                    ctx.commands.showSelectionInspector();
                    EditorAction action{EditorActionType::SplitClip};
                    action.id   = hoveredClipPtr->id;
                    action.tick = cutTick;
                    ctx.submitAction(std::move(action));
                }
            }

            // Priority 3: Pen tool (click adds keyframe, drag marquee-selects) or Ctrl+Click on keyframe line in
            // Select.
            if (penPreviewTick.has_value()) {
                float const penX = scale.xAt(static_cast<float>(*penPreviewTick));
                drawKeyframeDiamond(
                    drawList,
                    penX,
                    keyCenterY,
                    keyRadius,
                    theme::withAlpha(theme::kKeyframe, 0x88),
                    theme::withAlpha(theme::kKeyframeOutline, 0xa0)
                );
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (penMode) {
                        startBoxPending(camera.id, true, *penPreviewTick);
                    } else {
                        EditorAction action{EditorActionType::AddCameraKeyframe};
                        action.id   = camera.id;
                        action.tick = *penPreviewTick;
                        ctx.submitAction(std::move(action));
                        queueCameraKeyframeSelection(camera.id, *penPreviewTick);
                        ctx.commands.showSelectionInspector();
                    }
                }
            } else if (mouseInRow && !overAnyKeyOnRow && penMode && !clickConsumed
                       && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                clickConsumed = true;
                startBoxPending(camera.id, false, -1);
            }

            // Priority 4: Alt+Left-Drag in Select mode marquee-selects keyframes right over clips.
            if (mouseInRow && !overAnyKeyOnRow && !clickConsumed && altBoxSelect
                && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                clickConsumed = true;
                startBoxPending(camera.id, false, -1);
            }

            // Clip right-click works across tools when not over a keyframe.
            if (hoveredClipPtr && !clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                clickConsumed = true;
                ctx.selection.select(state::editing::model::SelectedClip{hoveredClipPtr->id});
                ctx.commands.showSelectionInspector();
                mClipMenuClipId = hoveredClipPtr->id;
                mClipMenuTick   = std::clamp(scale.tickAt(mouse.x), hoveredClipPtr->inTick, hoveredClipPtr->outTick);
                mClipRenameId.clear();
                mFocusClipRename = false;
                widgets::openAnchoredPopup(
                    "##timeline-clip-menu",
                    {hoveredClipX0, blockTop},
                    {hoveredClipX1, blockBot}
                );
            }

            // BoxSelect tool: left-drag anywhere on the camera row starts marquee selection.
            if (mouseInRow && !clickConsumed && mTool == TimelineTool::BoxSelect
                && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                clickConsumed = true;
                startBoxPending(camera.id, false, -1);
                if (hoveredKeyTick.has_value()) mBoxClickKeyTick = *hoveredKeyTick;
            }

            // Priority 5 & 6: inline export eye, trim edges, and clip body in Select mode.
            if (hoveredClipPtr && mTool == TimelineTool::Select && !overAnyKeyOnRow && !penPreviewTick.has_value()
                && !altBoxSelect) {
                if (hoveredClipEye && !camera.locked) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        clickConsumed = true;
                        EditorAction action{EditorActionType::SetClipExportEnabled};
                        action.id    = hoveredClipPtr->id;
                        action.value = !hoveredClipPtr->exportEnabled;
                        ctx.submitAction(std::move(action));
                    }
                } else {
                    bool const clipEditable = !camera.locked && !hoveredClipPtr->locked;
                    bool       canSlideClip = false;
                    if (clipEditable && !hoveredClipLeftEdge && !hoveredClipRightEdge) {
                        auto const [minIn, maxOut] = clipBoundsOnCamera(camera, *hoveredClipPtr, state.totalTicks);
                        canSlideClip               = hoveredClipPtr->inTick > minIn || hoveredClipPtr->outTick < maxOut;
                    }
                    if (clipEditable && mClipDragMode == 0
                        && (hoveredClipLeftEdge || hoveredClipRightEdge || canSlideClip)) {
                        ImGui::SetMouseCursor(
                            (hoveredClipLeftEdge || hoveredClipRightEdge) ? ImGuiMouseCursor_ResizeEW
                                                                          : theme::kCursorGrab
                        );
                    }
                    if (!clickConsumed && !hoveredClipLeftEdge && !hoveredClipRightEdge
                        && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        clickConsumed = true;
                        mClipDragMode = 0;
                        mClipDragCameraId.clear();
                        mClipDragId.clear();
                        mClipDragMoved = false;
                        ctx.selection.select(state::editing::model::SelectedClip{hoveredClipPtr->id});
                        ctx.commands.showSelectionInspector();
                        mClipMenuClipId = hoveredClipPtr->id;
                        mClipMenuTick =
                            std::clamp(scale.tickAt(mouse.x), hoveredClipPtr->inTick, hoveredClipPtr->outTick);
                        mClipRenameId.clear();
                        mFocusClipRename = true;
                        widgets::openAnchoredPopup(
                            "##timeline-clip-menu",
                            {hoveredClipX0, blockTop},
                            {hoveredClipX1, blockBot}
                        );
                    } else if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        clickConsumed = true;
                        ctx.selection.select(state::editing::model::SelectedClip{hoveredClipPtr->id});
                        ctx.commands.showSelectionInspector();
                        if (ctx.commands.isAutoPreviewEnabled()) {
                            EditorAction previewAction{EditorActionType::SetPreviewCamera};
                            previewAction.id = camera.id;
                            ctx.submitAction(std::move(previewAction));
                        }
                        if (clipEditable) {
                            if (hoveredClipLeftEdge || hoveredClipRightEdge || canSlideClip) {
                                mClipDragMode        = hoveredClipLeftEdge ? 1 : (hoveredClipRightEdge ? 2 : 3);
                                mClipDragCameraId    = camera.id;
                                mClipDragId          = hoveredClipPtr->id;
                                mClipDragStartMouseX = mouse.x;
                                mClipDragOrigInTick  = hoveredClipPtr->inTick;
                                mClipDragOrigOutTick = hoveredClipPtr->outTick;
                                mClipDragInTick      = hoveredClipPtr->inTick;
                                mClipDragOutTick     = hoveredClipPtr->outTick;
                                mClipDragMoved       = false;
                            } else {
                                startBoxPending(camera.id, false, -1);
                                mBoxClickClipId = hoveredClipPtr->id;
                            }
                        } else {
                            submitSeek(
                                ctx,
                                std::clamp(scale.tickAt(mouse.x), hoveredClipPtr->inTick, hoveredClipPtr->outTick)
                            );
                        }
                    }
                }
            }

            // Priority 7: empty gap on row (outside any clip).
            if (mouseInRow && !overAnyKeyOnRow && !clickConsumed) {
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    clickConsumed = true;
                    int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
                    if (mSnapEnabled) {
                        int const  snapped = snapTick(tick);
                        bool const inClip  = std::ranges::any_of(camera.clips, [&](auto const& c) {
                            return c.inTick <= snapped && snapped < c.outTick;
                        });
                        if (!inClip) tick = snapped;
                    }
                    mLaneMenuCameraId   = camera.id;
                    mLaneMenuTick       = tick;
                    float const anchorX = scale.xAt(static_cast<float>(tick));
                    widgets::openAnchoredPopup("##timeline-lane-menu", {anchorX, blockTop}, {anchorX, blockBot});
                } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    clickConsumed = true;
                    if (mTool == TimelineTool::Select) {
                        startBoxPending(camera.id, false, -1);
                    } else {
                        ctx.selection.select(state::editing::model::SelectedCamera{camera.id});
                        ctx.commands.showSelectionInspector();
                        submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
                    }
                }
            }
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
    if (allowInput && ctx.gesture.longPressTriggered && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        ImVec2 const lpPos{ctx.gesture.longPressX, ctx.gesture.longPressY};
        if (contains({layout.canvasLeft, layout.rulerTop}, {layout.fullMax.x, layout.bodyBottom}, lpPos)) {
            mBoxPending                           = false;
            mBoxSelecting                         = false;
            mRulerDragTick                        = -1;
            mMarkerDragId.clear();
            mGroupDrag                            = false;
            mDraggingKeyframeCameraId.clear();
            mClipDragMode                         = 0;
            mClipDragCameraId.clear();
            mClipDragId.clear();
            mDraggingSpeedKeyframeOriginTick      = -1;
            mDraggingFreezeKeyframeOriginTick     = -1;
            mDraggingTimelapseKeyframeOriginTick  = -1;
            mDraggingTimeOfDayKeyframeOriginTick  = -1;
            mTimeOfDayGroupDrag                   = false;
            mDraggingWeatherKeyframeOriginTick    = -1;
            mWeatherGroupDrag                     = false;
            mDraggingAudioClipId.clear();
            mDraggingAudioTrackId.clear();

            if (lpPos.y < layout.bodyTop) {
                std::string const hitMarker = markerAt(ctx, layout, scale, lpPos);
                if (!hitMarker.empty()) {
                    auto const marker =
                        std::ranges::find(project->markers, hitMarker, &state::editing::model::Marker::id);
                    if (marker != project->markers.end()) {
                        ctx.selection.select(state::editing::model::SelectedMarker{hitMarker});
                        ctx.commands.showSelectionInspector();
                        mMarkerMenuId = hitMarker;
                        mMarkerRenameId.clear();
                        float const x = scale.xAt(static_cast<float>(marker->tick));
                        widgets::openAnchoredPopup("##timeline-marker-menu", {x, layout.rulerTop}, {x, layout.bodyTop});
                    }
                } else {
                    mRulerMenuTick = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                    ImVec2 const anchor{scale.xAt(static_cast<float>(mRulerMenuTick)), layout.rulerTop};
                    widgets::openAnchoredPopup("##timeline-ruler-menu", anchor, {anchor.x, layout.bodyTop});
                }
            } else {
                float       rowY    = layout.camerasTop - mScrollY;
                bool        handled = false;
                float const rowPad  = std::max(2.5f, std::round(3.0f * uiScale));
                for (auto const& row : mTrackTree.rows()) {
                    float const rowBottom = rowY + row.height;
                    if (lpPos.y >= rowY && lpPos.y < rowBottom) {
                        float const lpBlockTop = rowY + rowPad;
                        float const lpBlockBot = rowBottom - rowPad;
                        int         tick       = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                        if (mSnapEnabled) tick = snapTick(tick);
                        float const anchorX = scale.xAt(static_cast<float>(tick));
                        switch (row.kind) {
                        case TrackRowKind::Camera: {
                            if (row.cameraIndex >= 0 && row.cameraIndex < static_cast<int>(project->cameras.size())) {
                                auto const&        camera     = project->cameras[row.cameraIndex];
                                float const        keyCenterY = std::round(lpBlockTop + (lpBlockBot - lpBlockTop) * 0.515f);
                                std::optional<int> hitKeyTick;
                                float              hitKeyX      = 0.0f;
                                float              hitKeyRadius = keyRadius;
                                bool               hitKeySel    = false;
                                float              bestDist     = std::numeric_limits<float>::max();
                                for (auto const& [keyTick, _] : camera.keysByTick) {
                                    bool const  sel       = ctx.selection.isKeyframeSelected(camera.id, keyTick);
                                    float const kx        = scale.xAt(static_cast<float>(keyTick));
                                    float const radius    = sel ? keyRadius + 1.0f : keyRadius;
                                    float const hitRadius = radius + keyHitExtra;
                                    float const distX     = std::abs(lpPos.x - kx);
                                    if (distX <= hitRadius + 4.0f && std::abs(lpPos.y - keyCenterY) <= hitRadius + 5.0f
                                        && distX < bestDist) {
                                        bestDist     = distX;
                                        hitKeyTick   = keyTick;
                                        hitKeyX      = kx;
                                        hitKeyRadius = radius;
                                        hitKeySel    = sel;
                                    }
                                }
                                if (hitKeyTick.has_value()) {
                                    mKeyframeMenuCameraId = camera.id;
                                    mKeyframeMenuTick     = *hitKeyTick;
                                    mKeyframeMenuTickEdit = *hitKeyTick;
                                    mKeyframeMenuGroup    = hitKeySel && ctx.selection.keyframeCount() > 1;
                                    if (!mKeyframeMenuGroup) {
                                        ctx.selection.select(state::editing::model::SelectedKeyframe{camera.id, *hitKeyTick});
                                        ctx.commands.showSelectionInspector();
                                    }
                                    widgets::openAnchoredPopup(
                                        "##timeline-keyframe-menu",
                                        {hitKeyX - hitKeyRadius, keyCenterY - hitKeyRadius},
                                        {hitKeyX + hitKeyRadius, keyCenterY + hitKeyRadius}
                                    );
                                } else {
                                    state::editing::model::Clip const* hitClip   = nullptr;
                                    float                              hitClipX0 = 0.0f;
                                    float                              hitClipX1 = 0.0f;
                                    for (auto const& clip : camera.clips) {
                                        float const cx0 = std::max(layout.canvasLeft, scale.xAt(static_cast<float>(clip.inTick)));
                                        float const cx1 = std::min(layout.fullMax.x, scale.xAt(static_cast<float>(clip.outTick)));
                                        if (cx1 > cx0 && lpPos.x >= cx0 && lpPos.x <= cx1) {
                                            hitClip   = &clip;
                                            hitClipX0 = cx0;
                                            hitClipX1 = cx1;
                                            break;
                                        }
                                    }
                                    if (hitClip) {
                                        ctx.selection.select(state::editing::model::SelectedClip{hitClip->id});
                                        ctx.commands.showSelectionInspector();
                                        mClipMenuClipId = hitClip->id;
                                        mClipMenuTick =
                                            std::clamp(scale.tickAt(lpPos.x), hitClip->inTick, hitClip->outTick);
                                        mClipRenameId.clear();
                                        mFocusClipRename = false;
                                        widgets::openAnchoredPopup(
                                            "##timeline-clip-menu",
                                            {hitClipX0, lpBlockTop},
                                            {hitClipX1, lpBlockBot}
                                        );
                                    } else {
                                        mLaneMenuCameraId = camera.id;
                                        mLaneMenuTick     = tick;
                                        widgets::openAnchoredPopup(
                                            "##timeline-lane-menu",
                                            {anchorX, lpBlockTop},
                                            {anchorX, lpBlockBot}
                                        );
                                    }
                                }
                            }
                            break;
                        }
                        case TrackRowKind::Speed:
                            mSpeedLaneMenuTick = tick;
                            ctx.selection.selectSpeedTrack();
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##timeline-speed-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        case TrackRowKind::Freeze:
                            mFreezeLaneMenuTick = tick;
                            ctx.selection.selectFreezeTrack();
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##timeline-freeze-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        case TrackRowKind::Timelapse:
                            mTimelapseLaneMenuTick = tick;
                            ctx.selection.selectTimelapseTrack();
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##timeline-timelapse-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        case TrackRowKind::TimeOfDay:
                            mTimeOfDayLaneMenuTick = tick;
                            ctx.selection.selectTimeOfDayTrack();
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##timeline-time-of-day-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        case TrackRowKind::Weather:
                            mWeatherLaneMenuTick = tick;
                            ctx.selection.selectWeatherTrack();
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##weather-lane-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        case TrackRowKind::Audio:
                            mAudioTrackMenuId  = row.id;
                            mAudioLaneMenuTick = tick;
                            ctx.selection.selectAudioTrack(row.id);
                            ctx.commands.showSelectionInspector();
                            widgets::openAnchoredPopup("##timeline-audio-menu", {anchorX, lpBlockTop}, {anchorX, lpBlockBot});
                            break;
                        }
                        handled = true;
                        break;
                    }
                    rowY = rowBottom;
                }
                if (!handled) {
                    mRulerMenuTick           = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                    float const rulerAnchorX = scale.xAt(static_cast<float>(mRulerMenuTick));
                    widgets::openAnchoredPopup("##timeline-ruler-menu", {rulerAnchorX, lpPos.y}, {rulerAnchorX, lpPos.y});
                }
            }
        }
    }
    drawContextMenus(ctx);

    // Shift snaps a drag onto nearby edit points; otherwise the whole-second grid applies when enabled.
    auto const dragTarget = [&](std::function<bool(std::string const&, int)> const& skipKey) {
        int const raw = tickFromMouse();
        return shiftSnap ? snapToEditPoints(ctx, raw, scale.pixelsPerTick, true, true, skipKey, {}) : snapTick(raw);
    };

    if (allowInput && mGroupDrag) {
        if (ImGui::GetMousePos().x != mDraggingKeyframeStartMouseX) mDraggingKeyframeMoved = true;
        auto const& keys = ctx.selection.keyframes();
        int         delta = 0;
        if (mDraggingKeyframeMoved && !keys.empty()) {
            int const target =
                dragTarget([&](std::string const& id, int tick) { return ctx.selection.isKeyframeSelected(id, tick); });
            delta = target - mDraggingKeyframeStartTick;
            // Clamp the whole set into the replay, then refuse deltas that would land on a key outside the set.
            int minTick = std::numeric_limits<int>::max();
            int maxTick = std::numeric_limits<int>::min();
            for (auto const& key : keys) {
                minTick = std::min(minTick, key.tick);
                maxTick = std::max(maxTick, key.tick);
            }
            delta = std::clamp(delta, -minTick, state.totalTicks - maxTick);
            bool const collides = std::ranges::any_of(keys, [&](auto const& key) {
                auto const camera =
                    std::ranges::find(project->cameras, key.trackId, &state::editing::model::CameraEntity::id);
                if (camera == project->cameras.end()) return false;
                int const moved = key.tick + delta;
                return camera->keysByTick.contains(moved) && !ctx.selection.isKeyframeSelected(key.trackId, moved);
            });
            if (collides) delta = mGroupDragDelta;
        }
        mGroupDragDelta     = delta;
        float const markerX = scale.xAt(static_cast<float>(mDraggingKeyframeStartTick + delta));
        drawList->AddLine(
            {markerX, layout.bodyTop},
            {markerX, layout.bodyBottom},
            theme::withAlpha(theme::kKeyframeSelected, 180),
            1.0f
        );
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mDraggingKeyframeMoved && delta != 0) {
                EditorAction action{EditorActionType::MoveCameraKeyframes};
                action.keyframeRefs = selectedKeyframeRefs(ctx);
                action.tick         = delta;
                ctx.submitAction(std::move(action));
                std::vector<state::editing::model::SelectedKeyframe> moved;
                for (auto const& key : keys) moved.push_back({key.trackId, key.tick + delta});
                queueKeyframeSelection(std::move(moved));
            } else if (!mDraggingKeyframeMoved) {
                ctx.selection.select(
                    state::editing::model::SelectedKeyframe{mDraggingKeyframeCameraId, mDraggingKeyframeStartTick}
                );
                ctx.commands.showSelectionInspector();
                submitSeek(ctx, mDraggingKeyframeStartTick);
            }
            mGroupDrag      = false;
            mGroupDragDelta = 0;
            mDraggingKeyframeCameraId.clear();
            mDraggingKeyframeStartTick = -1;
            mDraggingKeyframeMoved     = false;
        }
    } else if (allowInput && !mDraggingKeyframeCameraId.empty()) {
        // Any horizontal movement latches into a drag, so a plain click only seeks.
        if (ImGui::GetMousePos().x != mDraggingKeyframeStartMouseX) mDraggingKeyframeMoved = true;
        int const candidateTick =
            mDraggingKeyframeMoved
                ? boundedKeyframeTick(dragTarget([&](std::string const& id, int tick) {
                      return id == mDraggingKeyframeCameraId && tick == mDraggingKeyframeStartTick;
                  }))
                : mDraggingKeyframeStartTick;
        mDraggingKeyframeTick = candidateTick;
        float const markerX   = scale.xAt(static_cast<float>(candidateTick));
        drawList->AddLine(
            {markerX, layout.bodyTop},
            {markerX, layout.bodyBottom},
            theme::withAlpha(theme::kKeyframeSelected, 180),
            1.0f
        );
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mDraggingKeyframeMoved) {
                if (candidateTick != mDraggingKeyframeStartTick) {
                    EditorAction action{EditorActionType::MoveCameraKeyframe};
                    action.id            = mDraggingKeyframeCameraId;
                    action.tick          = mDraggingKeyframeStartTick;
                    action.secondaryTick = candidateTick;
                    ctx.submitAction(std::move(action));
                    queueKeyframeSelection({{mDraggingKeyframeCameraId, candidateTick}});
                }
            } else {
                submitSeek(ctx, mDraggingKeyframeStartTick);
            }
            mDraggingKeyframeCameraId.clear();
            mDraggingKeyframeStartTick = -1;
            mDraggingKeyframeMoved     = false;
        }
    } else if (allowInput && mDraggingSpeedKeyframeOriginTick >= 0) {
        auto const& keys  = project->speedTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingSpeedKeyframeOriginTick);
        if (keyIt == keys.end() || project->speedTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingSpeedKeyframeOriginTick = -1;
            mDraggingSpeedKeyframeTick       = -1;
            mDraggingSpeedKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingSpeedKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingSpeedKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingSpeedKeyframeOriginTick;
            if (mDraggingSpeedKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   mDraggingSpeedKeyframeOriginTick
                                               )
                                             : snapTick(raw);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingSpeedKeyframeTick = candidateTick;
            float const markerX        = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingSpeedKeyframeMoved) {
                    if (candidateTick != mDraggingSpeedKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveSpeedKeyframe};
                        action.tick          = mDraggingSpeedKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueSpeedKeyframeSelection(candidateTick);
                    }
                } else {
                    submitSeek(ctx, mDraggingSpeedKeyframeOriginTick);
                }
                mDraggingSpeedKeyframeOriginTick = -1;
                mDraggingSpeedKeyframeTick       = -1;
                mDraggingSpeedKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingFreezeKeyframeOriginTick >= 0) {
        auto const& keys  = project->freezeTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingFreezeKeyframeOriginTick);
        if (keyIt == keys.end() || project->freezeTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingFreezeKeyframeOriginTick = -1;
            mDraggingFreezeKeyframeTick       = -1;
            mDraggingFreezeKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingFreezeKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingFreezeKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingFreezeKeyframeOriginTick;
            if (mDraggingFreezeKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   mDraggingFreezeKeyframeOriginTick
                                               )
                                             : snapTick(raw);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingFreezeKeyframeTick = candidateTick;
            float const markerX         = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingFreezeKeyframeMoved) {
                    if (candidateTick != mDraggingFreezeKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveFreezeKeyframe};
                        action.tick          = mDraggingFreezeKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueFreezeKeyframeSelection(candidateTick);
                    }
                } else {
                    submitSeek(ctx, mDraggingFreezeKeyframeOriginTick);
                }
                mDraggingFreezeKeyframeOriginTick = -1;
                mDraggingFreezeKeyframeTick       = -1;
                mDraggingFreezeKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingTimelapseKeyframeOriginTick >= 0) {
        auto const& keys  = project->timelapseTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingTimelapseKeyframeOriginTick);
        if (keyIt == keys.end() || project->timelapseTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingTimelapseKeyframeOriginTick = -1;
            mDraggingTimelapseKeyframeTick       = -1;
            mDraggingTimelapseKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingTimelapseKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingTimelapseKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingTimelapseKeyframeOriginTick;
            if (mDraggingTimelapseKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   std::nullopt,
                                                   mDraggingTimelapseKeyframeOriginTick
                                               )
                                             : snapTick(raw);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingTimelapseKeyframeTick = candidateTick;
            float const markerX            = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimelapseKeyframeMoved) {
                    if (candidateTick != mDraggingTimelapseKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveTimelapseKeyframe};
                        action.tick          = mDraggingTimelapseKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueTimelapseKeyframeSelection(candidateTick);
                    }
                } else {
                    submitSeek(ctx, mDraggingTimelapseKeyframeOriginTick);
                }
                mDraggingTimelapseKeyframeOriginTick = -1;
                mDraggingTimelapseKeyframeTick       = -1;
                mDraggingTimelapseKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mTimeOfDayGroupDrag) {
        auto const& keys  = project->timeOfDayTrack.keysByTick;
        auto const  ticks = ctx.selection.selectedTimeOfDayKeyframes();
        if (project->timeOfDayTrack.locked || ticks.empty() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mTimeOfDayGroupDrag                  = false;
            mTimeOfDayGroupDragDelta             = 0;
            mDraggingTimeOfDayKeyframeOriginTick = -1;
            mDraggingTimeOfDayKeyframeTick       = -1;
            mDraggingTimeOfDayKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingTimeOfDayKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingTimeOfDayKeyframeMoved = true;
            }
            int delta = 0;
            if (mDraggingTimeOfDayKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           [&](int tick) { return ctx.selection.isTimeOfDayKeyframeSelected(tick); }
                                       )
                                     : snapTick(raw);
                delta            = target - mDraggingTimeOfDayKeyframeOriginTick;
                int minTick      = std::numeric_limits<int>::max();
                int maxTick      = std::numeric_limits<int>::min();
                for (int const tick : ticks) {
                    minTick = std::min(minTick, tick);
                    maxTick = std::max(maxTick, tick);
                }
                delta               = std::clamp(delta, -minTick, state.totalTicks - maxTick);
                bool const collides = std::ranges::any_of(ticks, [&](int tick) {
                    int const moved = tick + delta;
                    return keys.contains(moved) && !ctx.selection.isTimeOfDayKeyframeSelected(moved);
                });
                if (collides) delta = mTimeOfDayGroupDragDelta;
            }
            mTimeOfDayGroupDragDelta = delta;
            float const markerX      = scale.xAt(static_cast<float>(mDraggingTimeOfDayKeyframeOriginTick + delta));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimeOfDayKeyframeMoved && delta != 0) {
                    EditorAction action{EditorActionType::MoveTimeOfDayKeyframes};
                    action.ticks         = ticks;
                    action.secondaryTick = delta;
                    ctx.submitAction(std::move(action));
                    std::vector<int> moved;
                    moved.reserve(ticks.size());
                    for (int const tick : ticks) moved.push_back(tick + delta);
                    queueTimeOfDayKeyframesSelection(std::move(moved));
                } else if (!mDraggingTimeOfDayKeyframeMoved) {
                    ctx.selection.selectTimeOfDayKeyframe(mDraggingTimeOfDayKeyframeOriginTick);
                    ctx.commands.showSelectionInspector();
                    submitSeek(ctx, mDraggingTimeOfDayKeyframeOriginTick);
                }
                mTimeOfDayGroupDrag                  = false;
                mTimeOfDayGroupDragDelta             = 0;
                mDraggingTimeOfDayKeyframeOriginTick = -1;
                mDraggingTimeOfDayKeyframeTick       = -1;
                mDraggingTimeOfDayKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingTimeOfDayKeyframeOriginTick >= 0) {
        auto const& keys  = project->timeOfDayTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingTimeOfDayKeyframeOriginTick);
        if (keyIt == keys.end() || project->timeOfDayTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingTimeOfDayKeyframeOriginTick = -1;
            mDraggingTimeOfDayKeyframeTick       = -1;
            mDraggingTimeOfDayKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingTimeOfDayKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingTimeOfDayKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingTimeOfDayKeyframeOriginTick;
            if (mDraggingTimeOfDayKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           [&](int tick) { return tick == mDraggingTimeOfDayKeyframeOriginTick; }
                                       )
                                     : snapTick(raw);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingTimeOfDayKeyframeTick = candidateTick;
            float const markerX            = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimeOfDayKeyframeMoved) {
                    if (candidateTick != mDraggingTimeOfDayKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveTimeOfDayKeyframe};
                        action.tick          = mDraggingTimeOfDayKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueTimeOfDayKeyframeSelection(candidateTick);
                    }
                } else {
                    submitSeek(ctx, mDraggingTimeOfDayKeyframeOriginTick);
                }
                mDraggingTimeOfDayKeyframeOriginTick = -1;
                mDraggingTimeOfDayKeyframeTick       = -1;
                mDraggingTimeOfDayKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mWeatherGroupDrag) {
        auto const& keys  = project->weatherTrack.keysByTick;
        auto const  ticks = ctx.selection.selectedWeatherKeyframes();
        if (project->weatherTrack.locked || ticks.empty() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mWeatherGroupDrag                  = false;
            mWeatherGroupDragDelta             = 0;
            mDraggingWeatherKeyframeOriginTick = -1;
            mDraggingWeatherKeyframeTick       = -1;
            mDraggingWeatherKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingWeatherKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingWeatherKeyframeMoved = true;
            }
            int delta = 0;
            if (mDraggingWeatherKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           {},
                                           [&](int tick) { return ctx.selection.isWeatherKeyframeSelected(tick); }
                                       )
                                     : snapTick(raw);
                delta            = target - mDraggingWeatherKeyframeOriginTick;
                int minTick      = std::numeric_limits<int>::max();
                int maxTick      = std::numeric_limits<int>::min();
                for (int const tick : ticks) {
                    minTick = std::min(minTick, tick);
                    maxTick = std::max(maxTick, tick);
                }
                delta               = std::clamp(delta, -minTick, state.totalTicks - maxTick);
                bool const collides = std::ranges::any_of(ticks, [&](int tick) {
                    int const moved = tick + delta;
                    return keys.contains(moved) && !ctx.selection.isWeatherKeyframeSelected(moved);
                });
                if (collides) delta = mWeatherGroupDragDelta;
            }
            mWeatherGroupDragDelta = delta;
            float const markerX    = scale.xAt(static_cast<float>(mDraggingWeatherKeyframeOriginTick + delta));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingWeatherKeyframeMoved && delta != 0) {
                    EditorAction action{EditorActionType::MoveWeatherKeyframes};
                    action.ticks         = ticks;
                    action.secondaryTick = delta;
                    ctx.submitAction(std::move(action));
                    std::vector<int> moved;
                    moved.reserve(ticks.size());
                    for (int const tick : ticks) moved.push_back(tick + delta);
                    queueWeatherKeyframesSelection(std::move(moved));
                } else if (!mDraggingWeatherKeyframeMoved) {
                    ctx.selection.selectWeatherKeyframe(mDraggingWeatherKeyframeOriginTick);
                    ctx.commands.showSelectionInspector();
                    submitSeek(ctx, mDraggingWeatherKeyframeOriginTick);
                }
                mWeatherGroupDrag                  = false;
                mWeatherGroupDragDelta             = 0;
                mDraggingWeatherKeyframeOriginTick = -1;
                mDraggingWeatherKeyframeTick       = -1;
                mDraggingWeatherKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingWeatherKeyframeOriginTick >= 0) {
        auto const& keys  = project->weatherTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingWeatherKeyframeOriginTick);
        if (keyIt == keys.end() || project->weatherTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingWeatherKeyframeOriginTick = -1;
            mDraggingWeatherKeyframeTick       = -1;
            mDraggingWeatherKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (std::abs(ImGui::GetMousePos().x - mDraggingWeatherKeyframeStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingWeatherKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingWeatherKeyframeOriginTick;
            if (mDraggingWeatherKeyframeMoved) {
                int const raw    = tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   std::nullopt,
                                                   std::nullopt,
                                                   {},
                                                   {},
                                                   [&](int tick) { return tick == mDraggingWeatherKeyframeOriginTick; }
                                               )
                                             : snapTick(raw);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingWeatherKeyframeTick = candidateTick;
            float const markerX          = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingWeatherKeyframeMoved) {
                    if (candidateTick != mDraggingWeatherKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveWeatherKeyframe};
                        action.tick          = mDraggingWeatherKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueWeatherKeyframeSelection(candidateTick);
                    }
                } else {
                    submitSeek(ctx, mDraggingWeatherKeyframeOriginTick);
                }
                mDraggingWeatherKeyframeOriginTick = -1;
                mDraggingWeatherKeyframeTick       = -1;
                mDraggingWeatherKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mClipDragMode != 0) {
        auto const hit = state::editing::ClipOps::findClipWithCamera(*project, mClipDragId);
        if (!hit || hit.camera->locked || hit.clip->locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mClipDragMode = 0;
            mClipDragCameraId.clear();
            mClipDragId.clear();
            mClipDragMoved = false;
        } else {
            auto const* clip = hit.clip;
            if (std::abs(ImGui::GetMousePos().x - mClipDragStartMouseX) >= 2.0f * metrics::scale()) {
                mClipDragMoved = true;
            }
            ImGui::SetMouseCursor(
                (mClipDragMode == 1 || mClipDragMode == 2) ? ImGuiMouseCursor_ResizeEW : theme::kCursorGrabbing
            );
            auto const [minIn, maxOut] = clipBoundsOnCamera(*hit.camera, *clip, state.totalTicks);

            if (mClipDragMoved) {
                int const rawDelta = static_cast<int>(
                    std::round((ImGui::GetMousePos().x - mClipDragStartMouseX) / std::max(0.0001f, scale.pixelsPerTick))
                );
                if (mClipDragMode == 1) {
                    int targetIn = mClipDragOrigInTick + rawDelta;
                    if (shiftSnap) {
                        targetIn = snapToEditPoints(ctx, targetIn, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                    } else if (mSnapEnabled) {
                        targetIn = snapTick(targetIn);
                    }
                    mClipDragInTick  = std::clamp(targetIn, minIn, mClipDragOrigOutTick - 1);
                    mClipDragOutTick = mClipDragOrigOutTick;
                } else if (mClipDragMode == 2) {
                    int targetOut = mClipDragOrigOutTick + rawDelta;
                    if (shiftSnap) {
                        targetOut = snapToEditPoints(ctx, targetOut, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                    } else if (mSnapEnabled) {
                        targetOut = snapTick(targetOut);
                    }
                    mClipDragInTick  = mClipDragOrigInTick;
                    mClipDragOutTick = std::clamp(targetOut, mClipDragOrigInTick + 1, maxOut);
                } else {
                    int const len      = std::max(1, mClipDragOrigOutTick - mClipDragOrigInTick);
                    int       targetIn = mClipDragOrigInTick + rawDelta;
                    if (shiftSnap) {
                        int const snappedIn =
                            snapToEditPoints(ctx, targetIn, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                        int const guideAfterIn = mSnapGuideTick;
                        mSnapGuideTick         = -1;
                        int const snappedOutTick =
                            snapToEditPoints(ctx, targetIn + len, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                        int const  guideAfterOut = mSnapGuideTick;
                        int const  snappedOut    = snappedOutTick - len;
                        bool const hasIn         = snappedIn != targetIn;
                        bool const hasOut        = snappedOut != targetIn;
                        if (hasIn && (!hasOut || std::abs(snappedIn - targetIn) <= std::abs(snappedOut - targetIn))) {
                            targetIn       = snappedIn;
                            mSnapGuideTick = guideAfterIn;
                        } else if (hasOut) {
                            targetIn       = snappedOut;
                            mSnapGuideTick = guideAfterOut;
                        } else {
                            mSnapGuideTick = -1;
                        }
                    } else if (mSnapEnabled) {
                        targetIn = snapTick(targetIn);
                    }
                    targetIn         = std::clamp(targetIn, minIn, std::max(minIn, maxOut - len));
                    mClipDragInTick  = targetIn;
                    mClipDragOutTick = targetIn + len;
                }
            }
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mClipDragMoved
                    && (mClipDragInTick != mClipDragOrigInTick || mClipDragOutTick != mClipDragOrigOutTick)) {
                    EditorAction action{EditorActionType::MoveAndTrimClip};
                    action.id            = clip->id;
                    action.tick          = mClipDragInTick;
                    action.secondaryTick = mClipDragOutTick;
                    ctx.submitAction(std::move(action));
                } else if (!mClipDragMoved && mClipDragMode == 3) {
                    submitSeek(ctx, std::clamp(scale.tickAt(mClipDragStartMouseX), clip->inTick, clip->outTick));
                }
                mClipDragMode = 0;
                mClipDragCameraId.clear();
                mClipDragId.clear();
                mClipDragMoved = false;
            }
        }
    } else if (allowInput && !mDraggingAudioTrackId.empty() && !mDraggingAudioClipId.empty()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, mDraggingAudioTrackId);
        auto const* clip  = track ? state::editing::ClipOps::findAudioClip(*track, mDraggingAudioClipId) : nullptr;
        if (!track || !clip || track->locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingAudioTrackId.clear();
            mDraggingAudioClipId.clear();
            mDraggingAudioOriginTick = -1;
            mDraggingAudioDraftTick  = -1;
            mDraggingAudioMoved      = false;
        } else {
            ImGui::SetMouseCursor(theme::kCursorGrabbing);
            if (std::abs(ImGui::GetMousePos().x - mDraggingAudioStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingAudioMoved = true;
            }
            int candidateTick = mDraggingAudioOriginTick;
            if (mDraggingAudioMoved) {
                int const rawDelta = static_cast<int>(std::round(
                    (ImGui::GetMousePos().x - mDraggingAudioStartMouseX) / std::max(0.0001f, scale.pixelsPerTick)
                ));
                int       target   = mDraggingAudioOriginTick + rawDelta;
                if (shiftSnap) {
                    target = snapToEditPoints(
                        ctx,
                        target,
                        scale.pixelsPerTick,
                        true,
                        true,
                        {},
                        {},
                        {},
                        std::nullopt,
                        std::nullopt,
                        std::nullopt,
                        mDraggingAudioClipId
                    );
                } else if (mSnapEnabled) {
                    target = snapTick(target);
                }
                candidateTick = state.totalTicks > 0 ? std::clamp(target, 0, state.totalTicks) : std::max(0, target);
            }
            mDraggingAudioDraftTick = candidateTick;
            float const markerX     = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingAudioMoved) {
                    if (candidateTick != mDraggingAudioOriginTick) {
                        EditorAction action{EditorActionType::MoveAudioClip};
                        action.id          = mDraggingAudioTrackId;
                        action.secondaryId = mDraggingAudioClipId;
                        action.tick        = candidateTick;
                        ctx.submitAction(std::move(action));
                    }
                } else {
                    submitSeek(ctx, std::clamp(scale.tickAt(mDraggingAudioStartMouseX), 0, state.totalTicks));
                }
                mDraggingAudioTrackId.clear();
                mDraggingAudioClipId.clear();
                mDraggingAudioOriginTick = -1;
                mDraggingAudioDraftTick  = -1;
                mDraggingAudioMoved      = false;
            }
        }
    }

    float const playheadX = std::clamp(scale.xAt(static_cast<float>(displayTick)), layout.canvasLeft, layout.fullMax.x);
    if (allowInput && !clickConsumed && mMarkerDragId.empty() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && std::abs(ImGui::GetMousePos().x - playheadX) <= 6.0f && ImGui::GetMousePos().y >= layout.rulerTop
        && ImGui::GetMousePos().y < layout.bodyBottom) {
        mDraggingPlayhead = true;
        clickConsumed     = true;
    }
    if (allowInput && mDraggingPlayhead) {
        displayTick = tickFromMouse();
        if (shiftSnap) displayTick = snapToEditPoints(ctx, displayTick, scale.pixelsPerTick, false, true, {}, {});
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            submitSeek(ctx, displayTick);
            mDraggingPlayhead = false;
        }
    }
    if (allowInput && !clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && ImGui::GetMousePos().x >= layout.canvasLeft && ImGui::GetMousePos().x <= layout.fullMax.x
        && ImGui::GetMousePos().y >= layout.camerasTop && ImGui::GetMousePos().y < layout.bodyBottom) {
        if (mTool == TimelineTool::Select || mTool == TimelineTool::BoxSelect) {
            mBoxPending          = true;
            mBoxSelecting        = false;
            mBoxAdditive         = ImGui::GetIO().KeyCtrl;
            mBoxStart            = ImGui::GetMousePos();
            mBoxClickTimeOfDay   = false;
            mBoxClickWeather     = false;
            mPenPendingAdd       = false;
            mPenPendingTimeOfDay = false;
            mPenPendingWeather   = false;
            mPenPendingTick      = -1;
            mBoxClickCameraId.clear();
            mBoxClickClipId.clear();
            mBoxClickKeyTick = -1;
        } else {
            submitSeek(ctx, std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks));
        }
    }
    if (allowInput && mBoxPending) {
        if (mBoxSelecting) {
            drawList->AddRectFilled(boxMin, boxMax, theme::withAlpha(theme::kAccent, 0x30));
            drawList->AddRect(boxMin, boxMax, theme::withAlpha(theme::kAccent, 0xc0));
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mBoxSelecting) {
                auto const selectTimeOfDayHits = [&](std::vector<int> ticks) {
                    if (ticks.empty()) return;
                    if (ticks.size() == 1) ctx.selection.selectTimeOfDayKeyframe(ticks.front());
                    else ctx.selection.selectTimeOfDayKeyframes(std::move(ticks));
                    ctx.commands.showSelectionInspector();
                };
                auto const selectWeatherHits = [&](std::vector<int> ticks) {
                    if (ticks.empty()) return;
                    if (ticks.size() == 1) ctx.selection.selectWeatherKeyframe(ticks.front());
                    else ctx.selection.selectWeatherKeyframes(std::move(ticks));
                    ctx.commands.showSelectionInspector();
                };
                if (mBoxAdditive) {
                    if (!weatherBoxHits.empty()
                        && (mBoxClickWeather || (boxHits.empty() && cutBoxHits.empty() && timeOfDayBoxHits.empty()))) {
                        std::vector<int> merged = ctx.selection.selectedWeatherKeyframes();
                        for (int const hit : weatherBoxHits) {
                            if (!ctx.selection.isWeatherKeyframeSelected(hit)) merged.push_back(hit);
                        }
                        selectWeatherHits(std::move(merged));
                    } else if (!timeOfDayBoxHits.empty()
                               && (mBoxClickTimeOfDay || (boxHits.empty() && cutBoxHits.empty()))) {
                        std::vector<int> merged = ctx.selection.selectedTimeOfDayKeyframes();
                        for (int const hit : timeOfDayBoxHits) {
                            if (!ctx.selection.isTimeOfDayKeyframeSelected(hit)) merged.push_back(hit);
                        }
                        selectTimeOfDayHits(std::move(merged));
                    } else if (!boxHits.empty() || !cutBoxHits.empty() || !ctx.selection.keyframes().empty()
                               || !ctx.selection.clipCuts().empty()) {
                        std::vector<state::editing::model::SelectedKeyframe> mergedKeys = ctx.selection.keyframes();
                        for (auto const& hit : boxHits) {
                            if (!ctx.selection.isKeyframeSelected(hit.trackId, hit.tick)) mergedKeys.push_back(hit);
                        }
                        std::vector<state::editing::model::SelectedClipCut> mergedCuts = ctx.selection.clipCuts();
                        for (auto const& hit : cutBoxHits) {
                            if (!ctx.selection.isClipCutSelected(hit.cameraId, hit.startTick, hit.endTick)) {
                                mergedCuts.push_back(hit);
                            }
                        }
                        ctx.selection.setBoxSelection(std::move(mergedKeys), std::move(mergedCuts));
                        if (!boxHits.empty() || !cutBoxHits.empty()) {
                            ctx.commands.showSelectionInspector();
                        }
                    }
                } else if (mBoxClickWeather && !weatherBoxHits.empty()) {
                    selectWeatherHits(std::move(weatherBoxHits));
                } else if (mBoxClickTimeOfDay && !timeOfDayBoxHits.empty()) {
                    selectTimeOfDayHits(std::move(timeOfDayBoxHits));
                } else if (!boxHits.empty() || !cutBoxHits.empty()) {
                    ctx.selection.setBoxSelection(std::move(boxHits), std::move(cutBoxHits));
                    ctx.commands.showSelectionInspector();
                } else if (!timeOfDayBoxHits.empty()) {
                    selectTimeOfDayHits(std::move(timeOfDayBoxHits));
                } else if (!weatherBoxHits.empty()) {
                    selectWeatherHits(std::move(weatherBoxHits));
                } else {
                    ctx.selection.clear();
                }
            } else if (mPenPendingAdd && mPenPendingTimeOfDay && mPenPendingTick >= 0) {
                addTimeOfDayKeyframeAt(ctx, mPenPendingTick);
            } else if (mPenPendingAdd && mPenPendingWeather && mPenPendingTick >= 0) {
                addWeatherKeyframeAt(ctx, mPenPendingTick);
            } else if (mPenPendingAdd && !mBoxClickCameraId.empty() && mPenPendingTick >= 0) {
                EditorAction action{EditorActionType::AddCameraKeyframe};
                action.id   = mBoxClickCameraId;
                action.tick = mPenPendingTick;
                ctx.submitAction(std::move(action));
                queueCameraKeyframeSelection(mBoxClickCameraId, mPenPendingTick);
                ctx.commands.showSelectionInspector();
            } else if (!mBoxClickClipId.empty()) {
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mBoxAdditive) {
                // A Ctrl+click that never became a box leaves the selection alone.
            } else if (mBoxClickWeather) {
                ctx.selection.selectWeatherTrack();
                ctx.commands.showSelectionInspector();
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mBoxClickTimeOfDay) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.commands.showSelectionInspector();
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mTool == TimelineTool::BoxSelect && !mBoxClickCameraId.empty()) {
                bool handled = false;
                if (mBoxClickKeyTick >= 0) {
                    ctx.selection.select(state::editing::model::SelectedKeyframe{mBoxClickCameraId, mBoxClickKeyTick});
                    ctx.commands.showSelectionInspector();
                    handled = true;
                } else if (state.totalTicks > 0) {
                    auto const camIt = std::ranges::find(
                        project->cameras,
                        mBoxClickCameraId,
                        &state::editing::model::CameraEntity::id
                    );
                    if (camIt != project->cameras.end() && !camIt->locked) {
                        auto const  cuts = state::editing::ClipOps::collectCameraClipCuts(*camIt, state.totalTicks);
                        float const seamThreshold = 6.0f * uiScale;
                        float       bestSeamDist  = std::numeric_limits<float>::max();
                        std::optional<state::editing::model::SelectedClipCut> hitCut;
                        for (auto const& cut : cuts) {
                            if (cut.isSeam()) {
                                float const seamX = scale.xAt(static_cast<float>(cut.startTick));
                                float const dist  = std::abs(mBoxStart.x - seamX);
                                if (dist <= seamThreshold && dist < bestSeamDist) {
                                    bestSeamDist = dist;
                                    hitCut       = cut;
                                }
                            }
                        }
                        if (!hitCut) {
                            for (auto const& cut : cuts) {
                                if (cut.isGap()) {
                                    float const gx0 = scale.xAt(static_cast<float>(cut.startTick));
                                    float const gx1 = scale.xAt(static_cast<float>(cut.endTick));
                                    if (mBoxStart.x >= gx0 && mBoxStart.x <= gx1) {
                                        hitCut = cut;
                                        break;
                                    }
                                }
                            }
                        }
                        if (hitCut) {
                            ctx.selection.setClipCuts({*hitCut});
                            ctx.commands.showSelectionInspector();
                            handled = true;
                        }
                    }
                }
                if (!handled) {
                    submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
                }
            } else if (!mBoxClickCameraId.empty()) {
                ctx.selection.select(state::editing::model::SelectedCamera{mBoxClickCameraId});
                ctx.commands.showSelectionInspector();
                if (ctx.commands.isAutoPreviewEnabled()) {
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = mBoxClickCameraId;
                    ctx.submitAction(std::move(action));
                }
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else {
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            }
            mBoxPending          = false;
            mBoxSelecting        = false;
            mBoxClickTimeOfDay   = false;
            mBoxClickWeather     = false;
            mPenPendingAdd       = false;
            mPenPendingTimeOfDay = false;
            mPenPendingWeather   = false;
            mPenPendingTick      = -1;
            mBoxClickCameraId.clear();
            mBoxClickClipId.clear();
            mBoxClickKeyTick = -1;
        }
    }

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
        displayTick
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
        drawList->AddText(
            font,
            badge.fontSize,
            {badge.badgeX + (badge.badgeW - badge.textSize.x) * 0.5f,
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
