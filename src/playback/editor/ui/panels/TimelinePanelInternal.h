#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::editor::ui::timeline_detail {

[[nodiscard]] inline float cameraKeyframeCenterY(float blockTop, float blockBot) {
    return std::round(blockTop + (blockBot - blockTop) * 0.44f);
}

[[nodiscard]] inline float cameraClipVPad(float rowHeight, float uiScale) {
    return std::min(std::max(2.5f, std::round(3.0f * uiScale)), std::max(2.5f, std::round(rowHeight * 0.095f)));
}

inline constexpr float kMinZoomScale   = 1.0f;
inline constexpr float kMaxZoomScale   = 20.0f;
inline constexpr float kZoomStep       = 1.15f;
inline constexpr int   kTicksPerSecond = widgets::kTicksPerSecond;

inline constexpr ImU32 kFreezeAccent    = IM_COL32(96, 200, 255, 255);
inline constexpr ImU32 kTimelapseAccent = IM_COL32(180, 122, 255, 255);
inline constexpr ImU32 kTimeOfDayAccent = IM_COL32(246, 184, 76, 255);
inline constexpr ImU32 kWeatherAccent   = IM_COL32(0x52, 0xa8, 0xe8, 0xff);
inline constexpr ImU32 kAudioAccent     = IM_COL32(52, 211, 153, 255);

struct PlayheadBadgeMetrics {
    float       playheadX{};
    float       badgeX{};
    float       badgeY{};
    float       badgeW{};
    float       badgeH{};
    float       fontSize{};
    ImVec2      textSize{};
    float       markerW{};
    float       markerGap{};
    std::string text;
};

[[nodiscard]] inline bool hasMarkerAt(auto const& project, int tick) {
    return project && std::ranges::any_of(project->markers, [tick](auto const& marker) { return marker.tick == tick; });
}

[[nodiscard]] PlayheadBadgeMetrics computePlayheadBadge(
    float                canvasLeft,
    float                canvasRight,
    float                rulerTop,
    float                headerHeight,
    TimelineScale const& scale,
    int                  displayTick,
    bool                 markerHere
);

[[nodiscard]] bool contains(ImVec2 const& minimum, ImVec2 const& maximum, ImVec2 const& point);

[[nodiscard]] std::pair<int, int> clipBoundsOnCamera(
    state::editing::model::CameraEntity const& camera,
    state::editing::model::Clip const&         clip,
    int                                        totalTicks
);

[[nodiscard]] std::string elideTextToWidth(ImFont* font, float fontSize, std::string_view text, float maxWidth);

void drawCompactIconAtCentre(
    ImDrawList*   drawList,
    char const*   icon,
    ImVec2 const& centre,
    float         glyphSize,
    ImU32         color
);

void drawKeyframeDiamond(ImDrawList* drawList, float x, float centerY, float radius, ImU32 fill, ImU32 outline);

void drawKeyframeSquare(ImDrawList* drawList, float x, float centerY, float radius, ImU32 fill, ImU32 outline);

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
);

void drawDiagonalHatch(
    ImDrawList*   drawList,
    ImVec2 const& min,
    ImVec2 const& max,
    ImU32         color,
    float         spacing,
    float         thickness = 1.0f
);

void drawDashedHorizontalLine(
    ImDrawList* drawList,
    float       x0,
    float       x1,
    float       y,
    ImU32       color,
    float       dashLen,
    float       gapLen,
    float       thickness = 1.0f
);

[[nodiscard]] bool defaultFreezeStateAt(state::editing::model::FreezeTrack const& track, int tick);

[[nodiscard]] char const* weatherModeIcon(state::editing::model::WeatherOverride mode);

[[nodiscard]] std::string weatherModeLabel(state::editing::model::WeatherOverride mode);

[[nodiscard]] std::vector<state::editing::model::KeyframeRef> selectedKeyframeRefs(EditorFrameContext const& ctx);

} // namespace playback::editor::ui::timeline_detail
