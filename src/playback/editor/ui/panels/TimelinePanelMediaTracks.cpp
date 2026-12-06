#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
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

constexpr ImU32 kAudioErrorEdge          = IM_COL32(235, 110, 82, 220);
constexpr ImU32 kAudioErrorText          = IM_COL32(255, 140, 118, 255);
constexpr ImU32 kClipStudioBase          = IM_COL32(0x17, 0x1c, 0x25, 0xe4);
constexpr ImU32 kClipStudioBaseDisabled  = IM_COL32(0x16, 0x1a, 0x22, 0xc0);
constexpr ImU32 kClipTopHighlight        = IM_COL32(255, 255, 255, 34);
constexpr ImU32 kClipTopHighlightMuted   = IM_COL32(255, 255, 255, 18);
constexpr ImU32 kClipRimRest             = IM_COL32(255, 255, 255, 41);
constexpr ImU32 kClipRimDisabled         = IM_COL32(255, 255, 255, 26);

void drawClipTopSpecular(ImDrawList* drawList, float x0, float x1, float top, float bottom, float rounding, bool active) {
    if (x1 - x0 <= rounding + 2.0f || bottom - top <= 4.0f) return;
    drawList->PushClipRect({x0 + 1.0f, top}, {x1 - 1.0f, top + 2.0f}, true);
    drawList->AddLine(
        {x0 + rounding * 0.45f, top + 1.0f},
        {x1 - rounding * 0.45f, top + 1.0f},
        active ? kClipTopHighlight : kClipTopHighlightMuted,
        1.0f
    );
    drawList->PopClipRect();
}

void drawDiamondContrastHalo(ImDrawList* drawList, float x, float centerY, float radius, int alpha) {
    float const  hr = radius + 2.0f;
    ImVec2 const top{x, centerY - hr};
    ImVec2 const right{x + hr, centerY};
    ImVec2 const bottom{x, centerY + hr};
    ImVec2 const left{x - hr, centerY};
    drawList->AddQuadFilled(top, right, bottom, left, IM_COL32(10, 12, 16, alpha));
}

void drawSquareContrastHalo(ImDrawList* drawList, float x, float centerY, float radius, int alpha) {
    float const h = radius * 0.8f + 1.75f;
    drawList->AddRectFilled({x - h, centerY - h}, {x + h, centerY + h}, IM_COL32(10, 12, 16, alpha), 1.5f);
}

void drawCircleContrastHalo(ImDrawList* drawList, float x, float centerY, float radius, int alpha) {
    drawList->AddCircleFilled({x, centerY}, radius * 0.92f + 1.75f, IM_COL32(10, 12, 16, alpha));
}

using widgets::formatTick;

} // namespace

void TimelinePanel::drawAudioTrackRow(DrawPass& pass, TrackTreeRow const& row, RowMetrics const& rowMetrics) {
    auto const&  ctx              = pass.ctx;
    auto const&  state            = ctx.state;
    auto const&  project          = state.project;
    auto const&  layout           = pass.layout;
    auto const&  scale            = pass.scale;
    auto* const  drawList         = pass.drawList;
    bool const   allowInput       = pass.allowInput;
    float const  uiScale          = pass.uiScale;
    ImVec2 const mouse            = pass.mouse;
    bool&        clickConsumed    = pass.clickConsumed;
    auto const*  audioTimeMapping = pass.audioTimeMapping;
    float const  y                = rowMetrics.rowTop;
    float const  rowBottom        = rowMetrics.rowBottom;
    float const  blockTop         = rowMetrics.blockTop;
    float const  blockBot         = rowMetrics.blockBot;
    float const  cornerFontSize   = rowMetrics.cornerFontSize;
    float const  cornerCenterY    = rowMetrics.cornerCenterY;
    float const  eyeIconSize      = rowMetrics.eyeIconSize;

    auto const* audioTrack = state::editing::ClipOps::findAudioTrack(*project, row.id);
    if (audioTrack) {
        bool const trackEnabled = audioTrack->enabled;
        bool const trackMuted   = audioTrack->muted;
        bool const trackLocked  = audioTrack->locked;
        bool const mouseInRow =
            allowInput && contains({layout.canvasLeft, y}, {layout.fullMax.x, rowBottom}, mouse);
        auto const    selectedAudioClip = ctx.selection.selectedAudioClip();
        float const   rounding          = 5.0f * uiScale;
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
            bool const clipHovered = mouseInRow && contains({x0, blockTop}, {x1, blockBot}, mouse);
            bool const isFailed   = asset && asset->state == audio::external::AudioLoadState::Failed;
            bool const isPending  = !asset || asset->state == audio::external::AudioLoadState::Pending;
            bool const isReady    = asset && asset->state == audio::external::AudioLoadState::Ready;
            bool const activeClip = trackEnabled && !trackMuted && !clip.muted;

            ImU32 const baseTint = activeClip ? kAudioAccent : theme::kTrackDisabled;
            int const   fillAlpha =
                activeClip ? (clipSelected ? 0x56 : (clipHovered ? 0x48 : 0x3c)) : (clipSelected ? 0x3e : 0x26);
            drawList->AddRectFilled(
                {x0, blockTop},
                {x1, blockBot},
                activeClip ? kClipStudioBase : kClipStudioBaseDisabled,
                rounding
            );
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
                    IM_COL32(255, 255, 255, activeClip ? 38 : 22),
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

            drawClipTopSpecular(drawList, x0, x1, blockTop, blockBot, rounding, activeClip);

            ImU32 const borderCol = isFailed     ? kAudioErrorEdge
                                  : clipSelected ? theme::kSelected
                                  : clipHovered  ? theme::kAccent
                                  : activeClip   ? kClipRimRest
                                                 : kClipRimDisabled;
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

            if (clipHovered) {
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
                // At the cursor: an anchored menu is at least as wide as its anchor, and a clip can span the whole
                // timeline.
                widgets::openAnchoredPopup(
                    "##timeline-audio-clip-menu",
                    {ImGui::GetMousePos().x, blockTop},
                    {ImGui::GetMousePos().x, blockBot}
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
                if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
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
}

void TimelinePanel::drawCameraTrackRow(DrawPass& pass, TrackTreeRow const& row, RowMetrics const& rowMetrics) {
    auto const& ctx     = pass.ctx;
    auto const& state   = ctx.state;
    auto const& project = state.project;
    if (row.cameraIndex < 0 || row.cameraIndex >= static_cast<int>(project->cameras.size())) return;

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
    ImVec2 const boxMin         = pass.boxMin;
    ImVec2 const boxMax         = pass.boxMax;
    auto&        boxHits        = pass.boxHits;
    auto&        cutBoxHits     = pass.cutBoxHits;
    auto const*  selectedClip   = pass.selectedClip;
    float const  y              = rowMetrics.rowTop;
    float const  rowBottom      = rowMetrics.rowBottom;
    float const  blockTop       = rowMetrics.blockTop;
    float const  blockBot       = rowMetrics.blockBot;
    float const  keyCenterY     = rowMetrics.keyCenterY;
    float const  cornerFontSize = rowMetrics.cornerFontSize;
    float const  cornerH        = rowMetrics.cornerH;
    float const  cornerCenterY  = rowMetrics.cornerCenterY;
    float const  eyeIconSize    = rowMetrics.eyeIconSize;
    float const  belowFontSize  = rowMetrics.belowFontSize;

    auto const intervalEndForTick = [&](int tick) -> int {
        if (!state.cameraTimeline) return state.totalTicks;
        auto const& transitions = state.cameraTimeline->dimensionTransitionTicks();
        auto const  it          = std::lower_bound(transitions.begin(), transitions.end(), tick);
        return it == transitions.end() ? state.totalTicks : std::min(state.totalTicks, *it);
    };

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
            penTick = snapTick(penTick, state.totalTicks);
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
            int const   fillAlpha =
                activeClip ? (clipSelected ? 0x6c : (overClip ? 0x5c : 0x4e)) : (clipSelected ? 0x4c : 0x30);
            drawList->AddRectFilled(
                {drawX0, blockTop},
                {drawX1, blockBot},
                activeClip ? kClipStudioBase : kClipStudioBaseDisabled,
                rounding
            );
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
            drawClipTopSpecular(drawList, drawX0, drawX1, blockTop, blockBot, rounding, activeClip);
            ImU32 const clipRimCol = clipSelected ? theme::kSelected
                                   : overClip     ? theme::kAccent
                                   : activeClip   ? kClipRimRest
                                                  : kClipRimDisabled;
            drawList->AddRect(
                {drawX0, blockTop},
                {drawX1, blockBot},
                clipRimCol,
                rounding,
                0,
                clipSelected ? 1.5f : 1.0f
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
        ImU32 const baselineColor       = IM_COL32(255, 255, 255, rowHoveredForKeyAdd ? 84 : 38);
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
            bool const inBox = mBoxSelecting && !camera.locked && pass.boxContains(x, keyCenterY);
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
            int const haloAlpha = (!inActiveClip && !lit) ? 85 : 170;
            if (key.mode == Mode::Interpolated) {
                if (hold) {
                    drawSquareContrastHalo(drawList, x, keyCenterY, radius, haloAlpha);
                    drawKeyframeSquare(drawList, x, keyCenterY, radius, fill, outline);
                } else {
                    drawDiamondContrastHalo(drawList, x, keyCenterY, radius, haloAlpha);
                    drawKeyframeDiamond(drawList, x, keyCenterY, radius, fill, outline);
                }
            } else {
                drawCircleContrastHalo(drawList, x, keyCenterY, radius, haloAlpha);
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
            cutTick = snapTick(cutTick, state.totalTicks);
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
        drawDiamondContrastHalo(drawList, penX, keyCenterY, keyRadius, 110);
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
        // At the cursor: an anchored menu is at least as wide as its anchor, and a clip can span the whole
        // timeline.
        widgets::openAnchoredPopup("##timeline-clip-menu", {mouse.x, blockTop}, {mouse.x, blockBot});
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
                // At the cursor: an anchored menu is at least as wide as its anchor, and a clip can span the whole
                // timeline.
                widgets::openAnchoredPopup("##timeline-clip-menu", {mouse.x, blockTop}, {mouse.x, blockBot});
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
                int const  snapped = snapTick(tick, state.totalTicks);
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

} // namespace playback::editor::ui
