#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace timeline_detail;

namespace {

constexpr ImU32 kFreezeDelayTint         = IM_COL32(150, 232, 255, 255);
constexpr ImU32 kFreezeKeyFill           = IM_COL32(82, 205, 255, 255);
constexpr ImU32 kFreezeUnfreezeFill      = IM_COL32(118, 214, 152, 255);
constexpr ImU32 kFreezeUnfreezeOutline   = IM_COL32(236, 242, 248, 255);
constexpr ImU32 kTimelapseKeyFill        = IM_COL32(190, 136, 255, 255);
constexpr ImU32 kTimelapseInvalidFill    = IM_COL32(220, 68, 68, 72);
constexpr ImU32 kTimelapseInvalidEdge    = IM_COL32(235, 92, 82, 210);
constexpr ImU32 kTimelapseInvalidText    = IM_COL32(255, 118, 104, 255);
constexpr ImU32 kTimelapseInvalidKeyFill = IM_COL32(255, 95, 72, 255);
constexpr ImU32 kTimeOfDayKeyFill        = IM_COL32(250, 198, 92, 255);

using widgets::formatTick;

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

void TimelinePanel::drawSpeedTrackRow(DrawPass& pass, RowMetrics const& rowMetrics) {
    auto const&  ctx           = pass.ctx;
    auto const&  state         = ctx.state;
    auto const&  project       = state.project;
    auto const&  layout        = pass.layout;
    auto const&  scale         = pass.scale;
    auto* const  drawList      = pass.drawList;
    bool const   allowInput    = pass.allowInput;
    float const  uiScale       = pass.uiScale;
    ImVec2 const mouse         = pass.mouse;
    bool const   shiftSnap     = pass.shiftSnap;
    float const  keyRadius     = pass.keyRadius;
    float const  keyHitRadius  = pass.keyHitRadius;
    float const  keyHitExtra   = pass.keyHitExtra;
    bool&        clickConsumed = pass.clickConsumed;
    float const  y             = rowMetrics.rowTop;
    float const  rowBottom     = rowMetrics.rowBottom;
    float const  blockTop      = rowMetrics.blockTop;
    float const  blockBot      = rowMetrics.blockBot;

    auto const& speedTrack   = project->speedTrack;
    bool const  trackEnabled = speedTrack.enabled;
    bool const  trackLocked  = speedTrack.locked;
    float const plotTop      = blockTop + 1.0f * uiScale;
    float const plotBottom   = blockBot - 1.0f * uiScale;
    float const centerY      = speedToCurveY(1.0, plotTop, plotBottom);
    bool const  mouseInRow   = allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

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
        float const   oneXY = std::clamp(centerY - oneXSize.y - 1.0f * uiScale, plotTop, plotBottom - oneXSize.y);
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
                    drawList->AddQuadFilled({p0.x, centerY}, {p0.x, p0.y}, {p1.x, p1.y}, {p1.x, centerY}, fastFill);
                } else if (p0.y > centerY + 0.5f || p1.y > centerY + 0.5f) {
                    drawList->AddQuadFilled({p0.x, centerY}, {p0.x, p0.y}, {p1.x, p1.y}, {p1.x, centerY}, slowFill);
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
    if (mouseInRow && mTool != state::editor::TimelineTool::Razor) {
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
        if (mTool != state::editor::TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (mDraggingSpeedKeyframeOriginTick < 0) {
            if (auto const keyIt = speedTrack.keysByTick.find(*hoveredSpeedKeyTick);
                keyIt != speedTrack.keysByTick.end()) {
                char speedBuf[32]{};
                std::snprintf(speedBuf, sizeof(speedBuf), "%.2fx", keyIt->second.speed);
                std::string const tip = formatTick(*hoveredSpeedKeyTick) + " (" + std::to_string(*hoveredSpeedKeyTick)
                                      + "t) · " + speedBuf + " · "
                                      + interpolationTypeLabel(keyIt->second.interpolationType);
                widgets::hoverTooltip(tip.c_str());
            }
        }
        if (!clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed          = true;
            mSpeedKeyframeMenuTick = *hoveredSpeedKeyTick;
            ctx.selection.selectSpeedKeyframe(*hoveredSpeedKeyTick);
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup(
                "##timeline-speed-keyframe-menu",
                {hoveredSpeedKeyX - hoveredSpeedKeyRadius, hoveredSpeedKeyY - hoveredSpeedKeyRadius},
                {hoveredSpeedKeyX + hoveredSpeedKeyRadius, hoveredSpeedKeyY + hoveredSpeedKeyRadius}
            );
        } else if (!clickConsumed && mTool != state::editor::TimelineTool::BoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed     = true;
            int const keyTick = *hoveredSpeedKeyTick;
            ctx.selection.selectSpeedKeyframe(keyTick);
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    bool const penMode       = mTool == state::editor::TimelineTool::Pen;
    bool const ctrlSelectPen = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
    bool const altBoxSelect  = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyAlt;
    std::optional<int> penPreviewTick;
    if (mouseInRow && !overSpeedKey && !trackLocked && (penMode || ctrlSelectPen)) {
        int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
        if (shiftSnap) {
            penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
        } else if (mSnapEnabled) {
            penTick = snapTick(penTick, state.totalTicks);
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
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
        }
    } else if (mouseInRow && (!overSpeedKey || mTool == state::editor::TimelineTool::BoxSelect) && !clickConsumed) {
        if (!overSpeedKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed = true;
            int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
            mSpeedLaneMenuTick  = tick;
            float const anchorX = scale.xAt(static_cast<float>(tick));
            ctx.selection.selectSpeedTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup("##timeline-speed-menu", {anchorX, blockTop}, {anchorX, blockBot});
        } else if (!overSpeedKey && !trackLocked && mTool == state::editor::TimelineTool::Select
                   && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (shiftSnap) {
                addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
            } else if (mSnapEnabled) {
                addTick = snapTick(addTick, state.totalTicks);
            }
            addTick = std::clamp(addTick, 0, state.totalTicks);
            if (!speedTrack.keysByTick.contains(addTick)) {
                clickConsumed = true;
                float const sampled =
                    static_cast<float>(keyframe::sampleSpeedTrackAt(speedTrack, static_cast<long double>(addTick)));
                EditorAction action{EditorActionType::AddSpeedKeyframe};
                action.tick       = addTick;
                action.speedValue = sampled;
                ctx.submitAction(std::move(action));
                queueSpeedKeyframeSelection(addTick);
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            }
        } else if (mTool != state::editor::TimelineTool::BoxSelect && !altBoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed = true;
            ctx.selection.selectSpeedTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
            !trackEnabled
                ? theme::kKeyframeDisabled
                : (key.speed > 1.005f ? theme::kSpeedFast : (key.speed < 0.995f ? theme::kSpeedSlow : theme::kAccent));
        ImU32 const fill    = lit ? theme::kKeyframeSelected : nodeBase;
        ImU32 const outline = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
        drawKeyframeDiamond(drawList, kx, ky, radius, fill, outline);
    }
}

void TimelinePanel::drawFreezeTrackRow(DrawPass& pass, RowMetrics const& rowMetrics) {
    auto const&  ctx           = pass.ctx;
    auto const&  state         = ctx.state;
    auto const&  project       = state.project;
    auto const&  layout        = pass.layout;
    auto const&  scale         = pass.scale;
    auto* const  drawList      = pass.drawList;
    bool const   allowInput    = pass.allowInput;
    float const  uiScale       = pass.uiScale;
    ImVec2 const mouse         = pass.mouse;
    bool const   shiftSnap     = pass.shiftSnap;
    float const  keyRadius     = pass.keyRadius;
    float const  keyHitRadius  = pass.keyHitRadius;
    float const  keyHitExtra   = pass.keyHitExtra;
    bool&        clickConsumed = pass.clickConsumed;
    float const  y             = rowMetrics.rowTop;
    float const  rowBottom     = rowMetrics.rowBottom;
    float const  blockTop      = rowMetrics.blockTop;
    float const  blockBot      = rowMetrics.blockBot;

    auto const& freezeTrack  = project->freezeTrack;
    bool const  trackEnabled = freezeTrack.enabled;
    bool const  trackLocked  = freezeTrack.locked;
    float const bandTop      = blockTop + 3.0f * uiScale;
    float const bandBot      = blockBot - 3.0f * uiScale;
    float const bandCenterY  = (bandTop + bandBot) * 0.5f;
    float const bandRounding = 3.0f * uiScale;
    bool const  mouseInRow   = allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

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
                drawList
                    ->AddQuadFilled({delayX0, bandBot}, {delayX0, y0}, {delayX1, y1}, {delayX1, bandBot}, delayFill);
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
    if (mouseInRow && mTool != state::editor::TimelineTool::Razor) {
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
        if (mTool != state::editor::TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (mDraggingFreezeKeyframeOriginTick < 0) {
            if (auto const keyIt = freezeTrack.keysByTick.find(*hoveredFreezeKeyTick);
                keyIt != freezeTrack.keysByTick.end()) {
                std::string tip = formatTick(*hoveredFreezeKeyTick) + " (" + std::to_string(*hoveredFreezeKeyTick)
                                + "t) · "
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
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup(
                "##timeline-freeze-keyframe-menu",
                {hoveredFreezeKeyX - hoveredFreezeKeyRadius, bandCenterY - hoveredFreezeKeyRadius},
                {hoveredFreezeKeyX + hoveredFreezeKeyRadius, bandCenterY + hoveredFreezeKeyRadius}
            );
        } else if (!clickConsumed && mTool != state::editor::TimelineTool::BoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed     = true;
            int const keyTick = *hoveredFreezeKeyTick;
            ctx.selection.selectFreezeKeyframe(keyTick);
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    bool const penMode       = mTool == state::editor::TimelineTool::Pen;
    bool const ctrlSelectPen = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
    bool const altBoxSelect  = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyAlt;
    std::optional<int> penPreviewTick;
    if (mouseInRow && !overFreezeKey && !trackLocked && (penMode || ctrlSelectPen)) {
        int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
        if (shiftSnap) {
            penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
        } else if (mSnapEnabled) {
            penTick = snapTick(penTick, state.totalTicks);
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
    } else if (mouseInRow && (!overFreezeKey || mTool == state::editor::TimelineTool::BoxSelect) && !clickConsumed) {
        if (!overFreezeKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed = true;
            int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
            mFreezeLaneMenuTick = tick;
            float const anchorX = scale.xAt(static_cast<float>(tick));
            ctx.selection.selectFreezeTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup("##timeline-freeze-menu", {anchorX, blockTop}, {anchorX, blockBot});
        } else if (!overFreezeKey && !trackLocked && mTool == state::editor::TimelineTool::Select
                   && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (shiftSnap) {
                addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
            } else if (mSnapEnabled) {
                addTick = snapTick(addTick, state.totalTicks);
            }
            addTick = std::clamp(addTick, 0, state.totalTicks);
            if (!freezeTrack.keysByTick.contains(addTick)) {
                clickConsumed = true;
                addFreezeKeyframeAt(ctx, addTick);
            }
        } else if (mTool != state::editor::TimelineTool::BoxSelect && !altBoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed = true;
            ctx.selection.selectFreezeTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
}

void TimelinePanel::drawTimelapseTrackRow(DrawPass& pass, RowMetrics const& rowMetrics) {
    auto const&  ctx           = pass.ctx;
    auto const&  state         = ctx.state;
    auto const&  project       = state.project;
    auto const&  layout        = pass.layout;
    auto const&  scale         = pass.scale;
    auto* const  drawList      = pass.drawList;
    bool const   allowInput    = pass.allowInput;
    float const  uiScale       = pass.uiScale;
    ImVec2 const mouse         = pass.mouse;
    bool const   shiftSnap     = pass.shiftSnap;
    float const  keyRadius     = pass.keyRadius;
    float const  keyHitRadius  = pass.keyHitRadius;
    float const  keyHitExtra   = pass.keyHitExtra;
    bool&        clickConsumed = pass.clickConsumed;
    float const  y             = rowMetrics.rowTop;
    float const  rowBottom     = rowMetrics.rowBottom;
    float const  blockTop      = rowMetrics.blockTop;
    float const  blockBot      = rowMetrics.blockBot;

    auto const& timelapseTrack = project->timelapseTrack;
    bool const  trackEnabled   = timelapseTrack.enabled;
    bool const  trackLocked    = timelapseTrack.locked;
    float const bandTop        = blockTop + 3.0f * uiScale;
    float const bandBot        = blockBot - 3.0f * uiScale;
    float const bandCenterY    = (bandTop + bandBot) * 0.5f;
    float const bandRounding   = 3.0f * uiScale;
    bool const  mouseInRow     = allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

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

    auto const    segments      = keyframe::collectTimelapseSegments(*activeTrack);
    ImU32 const   segBase       = trackEnabled ? kTimelapseAccent : theme::kTrackDisabled;
    ImU32 const   segFill       = theme::withAlpha(segBase, trackEnabled ? 0x44 : 0x26);
    ImU32 const   segEdge       = theme::withAlpha(segBase, trackEnabled ? 0xc0 : 0x6c);
    ImU32 const   invFill       = trackEnabled ? kTimelapseInvalidFill : theme::withAlpha(kTimelapseInvalidFill, 36);
    ImU32 const   invEdge       = trackEnabled ? kTimelapseInvalidEdge : theme::withAlpha(kTimelapseInvalidEdge, 96);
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
                ImVec2 const      fullSize = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, fullLabel.c_str());
                if (fullSize.x <= availW) {
                    text = fullLabel;
                } else {
                    ImVec2 const durSize = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, durStr.c_str());
                    if (durSize.x <= availW) {
                        text = durStr;
                    }
                }
                if (!text.empty()) {
                    ImVec2 const textSize = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, text.c_str());
                    float const  tx       = x0 + ((x1 - x0) - textSize.x) * 0.5f;
                    float const  ty       = std::floor(bandCenterY - textSize.y * 0.5f + 0.5f);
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
                ImVec2 const textSize = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, invalidLabel.c_str());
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
    if (mouseInRow && mTool != state::editor::TimelineTool::Razor) {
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
        if (mTool != state::editor::TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (mDraggingTimelapseKeyframeOriginTick < 0) {
            if (auto const keyIt = timelapseTrack.keysByTick.find(*hoveredTimelapseKeyTick);
                keyIt != timelapseTrack.keysByTick.end()) {
                std::string tip = formatTick(*hoveredTimelapseKeyTick) + " (" + std::to_string(*hoveredTimelapseKeyTick)
                                + "t) -> " + "playback.refactorEditor.timelapse.outputTime"_tr() + " "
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
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup(
                "##timeline-timelapse-keyframe-menu",
                {hoveredTimelapseKeyX - hoveredTimelapseKeyRadius, bandCenterY - hoveredTimelapseKeyRadius},
                {hoveredTimelapseKeyX + hoveredTimelapseKeyRadius, bandCenterY + hoveredTimelapseKeyRadius}
            );
        } else if (!clickConsumed && mTool != state::editor::TimelineTool::BoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed     = true;
            int const keyTick = *hoveredTimelapseKeyTick;
            ctx.selection.selectTimelapseKeyframe(keyTick);
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    bool const penMode       = mTool == state::editor::TimelineTool::Pen;
    bool const ctrlSelectPen = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
    bool const altBoxSelect  = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyAlt;
    std::optional<int> penPreviewTick;
    if (mouseInRow && !overTimelapseKey && !trackLocked && (penMode || ctrlSelectPen)) {
        int penTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
        if (shiftSnap) {
            penTick = snapToEditPoints(ctx, penTick, scale.pixelsPerTick, true, true, {}, {});
        } else if (mSnapEnabled) {
            penTick = snapTick(penTick, state.totalTicks);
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
    } else if (mouseInRow && (!overTimelapseKey || mTool == state::editor::TimelineTool::BoxSelect) && !clickConsumed) {
        if (!overTimelapseKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed = true;
            int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
            mTimelapseLaneMenuTick = tick;
            float const anchorX    = scale.xAt(static_cast<float>(tick));
            ctx.selection.selectTimelapseTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup("##timeline-timelapse-menu", {anchorX, blockTop}, {anchorX, blockBot});
        } else if (!overTimelapseKey && !trackLocked && mTool == state::editor::TimelineTool::Select
                   && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (shiftSnap) {
                addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
            } else if (mSnapEnabled) {
                addTick = snapTick(addTick, state.totalTicks);
            }
            addTick = std::clamp(addTick, 0, state.totalTicks);
            if (!timelapseTrack.keysByTick.contains(addTick)) {
                clickConsumed = true;
                addTimelapseKeyframeAt(ctx, addTick);
            }
        } else if (mTool != state::editor::TimelineTool::BoxSelect && !altBoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed = true;
            ctx.selection.selectTimelapseTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
        bool const  conflict = activeIt != activeTrack->keysByTick.end() && activeIt != activeTrack->keysByTick.begin()
                           && std::prev(activeIt)->second.outputTicks >= activeIt->second.outputTicks;
        bool const  isWarning = singleKey || conflict;
        ImU32 const fill =
            !trackEnabled ? theme::kKeyframeDisabled : (isWarning ? kTimelapseInvalidKeyFill : kTimelapseKeyFill);
        ImU32 const outline = lit ? theme::kKeyframeSelected : theme::kKeyframeOutline;
        drawKeyframeDiamond(drawList, kx, bandCenterY, radius, fill, outline);
    }
}

void TimelinePanel::drawTimeOfDayTrackRow(DrawPass& pass, RowMetrics const& rowMetrics) {
    auto const&  ctx              = pass.ctx;
    auto const&  state            = ctx.state;
    auto const&  project          = state.project;
    auto const&  layout           = pass.layout;
    auto const&  scale            = pass.scale;
    auto* const  drawList         = pass.drawList;
    bool const   allowInput       = pass.allowInput;
    float const  uiScale          = pass.uiScale;
    ImVec2 const mouse            = pass.mouse;
    bool const   shiftSnap        = pass.shiftSnap;
    float const  keyRadius        = pass.keyRadius;
    float const  keyHitRadius     = pass.keyHitRadius;
    float const  keyHitExtra      = pass.keyHitExtra;
    bool&        clickConsumed    = pass.clickConsumed;
    float const  y                = rowMetrics.rowTop;
    float const  rowBottom        = rowMetrics.rowBottom;
    float const  blockTop         = rowMetrics.blockTop;
    float const  blockBot         = rowMetrics.blockBot;
    auto&        timeOfDayBoxHits = pass.timeOfDayBoxHits;

    auto const& timeOfDayTrack = project->timeOfDayTrack;
    bool const  trackEnabled   = timeOfDayTrack.enabled;
    bool const  trackLocked    = timeOfDayTrack.locked;
    float const plotTop        = blockTop + 1.0f * uiScale;
    float const plotBottom     = blockBot - 1.0f * uiScale;
    bool const  mouseInRow     = allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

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
    } else if (!mTimeOfDayGroupDrag && mDraggingTimeOfDayKeyframeOriginTick >= 0 && mDraggingTimeOfDayKeyframeTick >= 0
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
                double const tick =
                    std::clamp(static_cast<double>(scale.tickAtExact(sx)), 0.0, static_cast<double>(state.totalTicks));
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
        float const   midY          = std::clamp(guideY - midSize.y - 1.0f * uiScale, plotTop, plotBottom - midSize.y);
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
    if (mouseInRow && mTool != state::editor::TimelineTool::Razor) {
        float bestDist = std::numeric_limits<float>::max();
        for (auto const& [keyTick, key] : timeOfDayTrack.keysByTick) {
            bool const  selected  = ctx.selection.isTimeOfDayKeyframeSelected(keyTick);
            int const   drawnTick = drawnTickForTodKey(keyTick, selected);
            float const kx        = scale.xAt(static_cast<float>(drawnTick));
            if (kx < layout.canvasLeft - keyHitRadius || kx > layout.fullMax.x + keyHitRadius) continue;
            float const ky = timeOfDayToCurveY(static_cast<double>(key.timeOfDay), minTod, maxTod, plotTop, plotBottom);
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
        if (mTool != state::editor::TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (mDraggingTimeOfDayKeyframeOriginTick < 0) {
            if (auto const keyIt = timeOfDayTrack.keysByTick.find(*hoveredTodKeyTick);
                keyIt != timeOfDayTrack.keysByTick.end()) {
                std::string const tip = formatTick(*hoveredTodKeyTick) + " (" + std::to_string(*hoveredTodKeyTick)
                                      + "t) · " + std::to_string(keyIt->second.timeOfDay) + " ("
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            }
            widgets::openAnchoredPopup(
                "##timeline-time-of-day-keyframe-menu",
                {hoveredTodKeyX - hoveredTodKeyRadius, hoveredTodKeyY - hoveredTodKeyRadius},
                {hoveredTodKeyX + hoveredTodKeyRadius, hoveredTodKeyY + hoveredTodKeyRadius}
            );
        } else if (!clickConsumed && mTool != state::editor::TimelineTool::BoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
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
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                } else {
                    ctx.selection.selectTimeOfDayKeyframes(std::move(ticks));
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                }
            } else if (hoveredTodKeySelected && ctx.selection.selectedTimeOfDayKeyframes().size() > 1 && !trackLocked) {
                mTimeOfDayGroupDrag                   = true;
                mTimeOfDayGroupDragDelta              = 0;
                mDraggingTimeOfDayKeyframeOriginTick  = keyTick;
                mDraggingTimeOfDayKeyframeStartMouseX = mouse.x;
                mDraggingTimeOfDayKeyframeTick        = keyTick;
                mDraggingTimeOfDayKeyframeMoved       = false;
            } else {
                ctx.selection.selectTimeOfDayKeyframe(keyTick);
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    bool const penMode            = mTool == state::editor::TimelineTool::Pen;
    bool const ctrlSelectPen      = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
    bool const altBoxSelect       = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyAlt;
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
            penTick = snapTick(penTick, state.totalTicks);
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
    } else if (mouseInRow && (!overTodKey || mTool == state::editor::TimelineTool::BoxSelect) && !clickConsumed) {
        if (!overTodKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed = true;
            int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
            mTimeOfDayLaneMenuTick = tick;
            float const anchorX    = scale.xAt(static_cast<float>(tick));
            ctx.selection.selectTimeOfDayTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup("##timeline-time-of-day-menu", {anchorX, blockTop}, {anchorX, blockBot});
        } else if (!overTodKey && !trackLocked && mTool == state::editor::TimelineTool::Select
                   && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (shiftSnap) {
                addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
            } else if (mSnapEnabled) {
                addTick = snapTick(addTick, state.totalTicks);
            }
            addTick = std::clamp(addTick, 0, state.totalTicks);
            if (!timeOfDayTrack.keysByTick.contains(addTick)) {
                clickConsumed = true;
                addTimeOfDayKeyframeAt(ctx, addTick);
            }
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed = true;
            if (penMode || altBoxSelect || mTool == state::editor::TimelineTool::Select || mTool == state::editor::TimelineTool::BoxSelect) {
                startTodBoxPending(false, -1);
            } else {
                ctx.selection.selectTimeOfDayTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
        float const ky    = timeOfDayToCurveY(static_cast<double>(key.timeOfDay), minTod, maxTod, plotTop, plotBottom);
        bool const  inBox = mBoxSelecting && !trackLocked && pass.boxContains(kx, ky);
        if (inBox) timeOfDayBoxHits.push_back(keyTick);
        bool const  hovered = hoveredTodKeyTick && *hoveredTodKeyTick == keyTick;
        bool const  lit     = selected || dragging || inBox;
        float const radius  = lit ? keyRadius + 1.0f : (hovered ? keyRadius + 0.5f : keyRadius);
        ImU32 const fill =
            lit ? theme::kKeyframeSelected : (trackEnabled ? kTimeOfDayKeyFill : theme::kKeyframeDisabled);
        ImU32 const outline = lit ? theme::kIconHighlight : theme::kKeyframeOutline;
        drawKeyframeDiamond(drawList, kx, ky, radius, fill, outline);
    }
}

void TimelinePanel::drawWeatherTrackRow(DrawPass& pass, RowMetrics const& rowMetrics) {
    auto const&  ctx            = pass.ctx;
    auto const&  state          = ctx.state;
    auto const&  project        = state.project;
    auto const&  layout         = pass.layout;
    auto const&  scale          = pass.scale;
    auto* const  drawList       = pass.drawList;
    bool const   allowInput     = pass.allowInput;
    float const  uiScale        = pass.uiScale;
    ImVec2 const mouse          = pass.mouse;
    bool const   shiftSnap      = pass.shiftSnap;
    float const  keyRadius      = pass.keyRadius;
    float const  keyHitRadius   = pass.keyHitRadius;
    float const  keyHitExtra    = pass.keyHitExtra;
    bool&        clickConsumed  = pass.clickConsumed;
    float const  y              = rowMetrics.rowTop;
    float const  rowBottom      = rowMetrics.rowBottom;
    float const  blockTop       = rowMetrics.blockTop;
    float const  blockBot       = rowMetrics.blockBot;
    auto&        weatherBoxHits = pass.weatherBoxHits;

    auto const& weatherTrack = project->weatherTrack;
    bool const  trackEnabled = weatherTrack.enabled;
    bool const  trackLocked  = weatherTrack.locked;
    float const bandTop      = blockTop + 3.0f * uiScale;
    float const bandBot      = blockBot - 3.0f * uiScale;
    float const bandCenterY  = (bandTop + bandBot) * 0.5f;
    float const bandRounding = 3.0f * uiScale;
    bool const  mouseInRow   = allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);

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
    } else if (!mWeatherGroupDrag && mDraggingWeatherKeyframeOriginTick >= 0 && mDraggingWeatherKeyframeTick >= 0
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
                std::string const elided   = elideTextToWidth(labelFont, labelFontSize, modeText, contentRight - textX);
                if (!elided.empty()) {
                    ImVec2 const textSize = labelFont->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, elided.c_str());
                    float const  ty       = std::floor(bandCenterY - textSize.y * 0.5f + 0.5f);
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
    if (mouseInRow && mTool != state::editor::TimelineTool::Razor) {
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
        if (mTool != state::editor::TimelineTool::BoxSelect) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            }
            widgets::openAnchoredPopup(
                "##weather-keyframe-menu",
                {hoveredWeatherKeyX - hoveredWeatherKeyRadius, bandCenterY - hoveredWeatherKeyRadius},
                {hoveredWeatherKeyX + hoveredWeatherKeyRadius, bandCenterY + hoveredWeatherKeyRadius}
            );
        } else if (!clickConsumed && mTool != state::editor::TimelineTool::BoxSelect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            } else if (ImGui::GetIO().KeyCtrl && !trackLocked) {
                std::vector<int> ticks = ctx.selection.selectedWeatherKeyframes();
                auto const       it    = std::ranges::find(ticks, keyTick);
                if (it != ticks.end()) ticks.erase(it);
                else ticks.push_back(keyTick);
                if (ticks.empty()) {
                    ctx.selection.clear();
                } else if (ticks.size() == 1) {
                    ctx.selection.selectWeatherKeyframe(ticks.front());
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                } else {
                    ctx.selection.selectWeatherKeyframes(std::move(ticks));
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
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
    bool const penMode       = mTool == state::editor::TimelineTool::Pen;
    bool const ctrlSelectPen = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt;
    bool const altBoxSelect  = mTool == state::editor::TimelineTool::Select && ImGui::GetIO().KeyAlt;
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
            penTick = snapTick(penTick, state.totalTicks);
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
    } else if (mouseInRow && (!overWeatherKey || mTool == state::editor::TimelineTool::BoxSelect) && !clickConsumed) {
        if (!overWeatherKey && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            clickConsumed = true;
            int tick      = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
            mWeatherLaneMenuTick = tick;
            float const anchorX  = scale.xAt(static_cast<float>(tick));
            ctx.selection.selectWeatherTrack();
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            widgets::openAnchoredPopup("##weather-lane-menu", {anchorX, blockTop}, {anchorX, blockBot});
        } else if (!overWeatherKey && !trackLocked && mTool == state::editor::TimelineTool::Select
                   && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            int addTick = std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks);
            if (shiftSnap) {
                addTick = snapToEditPoints(ctx, addTick, scale.pixelsPerTick, true, true, {}, {});
            } else if (mSnapEnabled) {
                addTick = snapTick(addTick, state.totalTicks);
            }
            addTick = std::clamp(addTick, 0, state.totalTicks);
            if (!weatherTrack.keysByTick.contains(addTick)) {
                clickConsumed = true;
                addWeatherKeyframeAt(ctx, addTick);
            }
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            clickConsumed = true;
            if (penMode || altBoxSelect || mTool == state::editor::TimelineTool::Select || mTool == state::editor::TimelineTool::BoxSelect) {
                startWeatherBoxPending(false, -1);
            } else {
                ctx.selection.selectWeatherTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                submitSeek(ctx, std::clamp(scale.tickAt(mouse.x), 0, state.totalTicks));
            }
        }
    }

    // 6) Draw weather keyframe diamond nodes on top of the spans.
    for (auto const& [keyTick, key] : weatherTrack.keysByTick) {
        bool const selected = ctx.selection.isWeatherKeyframeSelected(keyTick);
        bool const dragging =
            (mWeatherGroupDrag && selected) || (!mWeatherGroupDrag && mDraggingWeatherKeyframeOriginTick == keyTick);
        int const   drawnTick = drawnTickForWeatherKey(keyTick, selected);
        float const kx        = scale.xAt(static_cast<float>(drawnTick));
        if (kx < layout.canvasLeft - keyRadius || kx > layout.fullMax.x + keyRadius) continue;
        bool const inBox = mBoxSelecting && !trackLocked && pass.boxContains(kx, bandCenterY);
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
}

} // namespace playback::editor::ui
