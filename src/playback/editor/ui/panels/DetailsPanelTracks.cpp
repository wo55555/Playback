#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace details_detail;

namespace {

[[nodiscard]] float speedToSliderT(float speed, float minSpeed = 0.25f, float maxSpeed = 8.0f) {
    float const safe = std::max(speed, minSpeed);
    if (safe <= 1.0f) {
        float const negSpan = std::max(0.001f, -std::log2(minSpeed));
        return 0.5f * (1.0f + std::clamp(std::log2(safe) / negSpan, -1.0f, 0.0f));
    }
    float const posSpan = std::max(0.001f, std::log2(maxSpeed));
    return 0.5f + 0.5f * std::clamp(std::log2(safe) / posSpan, 0.0f, 1.0f);
}

[[nodiscard]] float sliderTToSpeed(float t, float minSpeed = 0.25f, float maxSpeed = 8.0f) {
    float const clamped = std::clamp(t, 0.0f, 1.0f);
    if (clamped <= 0.5f) {
        float const negSpan = std::max(0.001f, -std::log2(minSpeed));
        return std::exp2((2.0f * clamped - 1.0f) * negSpan);
    }
    float const posSpan = std::max(0.001f, std::log2(maxSpeed));
    return std::exp2((2.0f * clamped - 1.0f) * posSpan);
}

[[nodiscard]] ImU32 speedAccentColor(float speed) {
    if (speed > 1.001f) return theme::kSpeedFast;
    if (speed < 0.999f) return theme::kSpeedSlow;
    return theme::kAccent;
}

[[nodiscard]] ImU32 brightenColor(ImU32 color, float amount) {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(color);
    c.x      = c.x + (1.0f - c.x) * amount;
    c.y      = c.y + (1.0f - c.y) * amount;
    c.z      = c.z + (1.0f - c.z) * amount;
    return ImGui::ColorConvertFloat4ToU32(c);
}

[[nodiscard]] ImU32 scaleAlpha(ImU32 color, float alphaScale) {
    int const alpha =
        static_cast<int>(std::lround(static_cast<float>((color >> IM_COL32_A_SHIFT) & 0xff) * alphaScale));
    return theme::withAlpha(color, std::clamp(alpha, 0, 255));
}

template <typename SubmitSpeedFn, typename FormatTooltipFn>
void drawLogSpeedSlider(
    char const*            id,
    bool                   editable,
    float                  committedSpeed,
    float                  minSliderSpeed,
    float                  maxSliderSpeed,
    float                  minClampSpeed,
    float                  maxClampSpeed,
    std::span<float const> snapPresets,
    bool&                  dragging,
    float&                 dragValue,
    SubmitSpeedFn&&        onCommit,
    FormatTooltipFn&&      formatTooltip
) {
    float const  scale      = metrics::scale();
    float const  availW     = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const  sliderH    = std::round(18.0f * scale);
    float const  thumbR     = 5.5f * scale;
    float const  railH      = 4.0f * scale;
    float const  alphaScale = editable ? 1.0f : ImGui::GetStyle().Alpha;
    ImVec2 const min        = ImGui::GetCursorScreenPos();
    ImVec2 const max        = {min.x + availW, min.y + sliderH};

    ImGui::InvisibleButton(id, {availW, sliderH});
    bool const    hovered    = ImGui::IsItemHovered();
    bool const    active     = ImGui::IsItemActive();
    ImGuiID const sliderId   = ImGui::GetItemID();
    ImGuiStorage* storage    = ImGui::GetStateStorage();
    bool          ignoreDrag = storage->GetBool(sliderId, false);
    if (!active) {
        ignoreDrag = false;
        storage->SetBool(sliderId, false);
    }

    float const trackMinX = min.x + thumbR;
    float const trackMaxX = std::max(trackMinX + 1.0f, max.x - thumbR);
    float const trackW    = trackMaxX - trackMinX;
    float const centerX   = min.x + availW * 0.5f;
    float const centerY   = (min.y + max.y) * 0.5f;

    if (editable) {
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            ignoreDrag = true;
            storage->SetBool(sliderId, true);
            dragging = false;
            onCommit(1.0f);
        } else if (active && !ignoreDrag && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            float const rawT     = std::clamp((ImGui::GetMousePos().x - trackMinX) / trackW, 0.0f, 1.0f);
            float       newSpeed = sliderTToSpeed(rawT, minSliderSpeed, maxSliderSpeed);
            if (ImGui::GetIO().KeyShift && !snapPresets.empty()) {
                float bestDist   = std::abs(rawT - speedToSliderT(snapPresets[0], minSliderSpeed, maxSliderSpeed));
                float bestPreset = snapPresets[0];
                for (size_t i = 1; i < snapPresets.size(); ++i) {
                    float const dist = std::abs(rawT - speedToSliderT(snapPresets[i], minSliderSpeed, maxSliderSpeed));
                    if (dist < bestDist) {
                        bestDist   = dist;
                        bestPreset = snapPresets[i];
                    }
                }
                newSpeed = bestPreset;
            }
            dragging  = true;
            dragValue = std::clamp(newSpeed, minClampSpeed, maxClampSpeed);
        } else if (dragging && (!active || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
            float const finalSpeed = dragValue;
            dragging               = false;
            onCommit(finalSpeed);
        }
    } else if (dragging) {
        dragging = false;
    }

    float const sliderSpeed = dragging ? dragValue : committedSpeed;
    float const t           = speedToSliderT(sliderSpeed, minSliderSpeed, maxSliderSpeed);
    float const thumbX      = trackMinX + t * trackW;
    float const railTop     = centerY - railH * 0.5f;
    float const railBottom  = centerY + railH * 0.5f;
    float const railRound   = railH * 0.5f;
    auto* const dl          = ImGui::GetWindowDrawList();

    dl->AddRectFilled(
        {trackMinX, railTop},
        {trackMaxX, railBottom},
        scaleAlpha(theme::kInputBg, alphaScale),
        railRound
    );
    dl->AddRect(
        {trackMinX, railTop},
        {trackMaxX, railBottom},
        scaleAlpha(theme::kBorder, alphaScale),
        railRound,
        0,
        1.0f
    );

    // Center 1.0x reference tick.
    dl->AddLine(
        {centerX, railTop - 3.0f * scale},
        {centerX, railBottom + 3.0f * scale},
        scaleAlpha(theme::kLine, alphaScale),
        std::max(1.0f, 1.25f * scale)
    );

    ImU32 const accent = speedAccentColor(sliderSpeed);
    if (sliderSpeed > 1.001f || sliderSpeed < 0.999f) {
        float const fillLeft  = std::min(centerX, thumbX);
        float const fillRight = std::max(centerX, thumbX);
        if (fillRight - fillLeft > 0.5f) {
            dl->AddRectFilled({fillLeft, railTop}, {fillRight, railBottom}, scaleAlpha(accent, alphaScale), railRound);
        }
    }

    ImU32 const thumbCol = (editable && (hovered || active)) ? brightenColor(accent, active ? 0.30f : 0.18f) : accent;
    dl->AddCircleFilled({thumbX, centerY}, thumbR, scaleAlpha(thumbCol, alphaScale));
    dl->AddCircle({thumbX, centerY}, thumbR, scaleAlpha(theme::kKeyframeOutline, alphaScale), 0, 1.0f * scale);

    std::string const tip = formatTooltip(sliderSpeed);
    widgets::itemTooltip(tip.c_str());
}

template <typename SubmitSpeedFn>
void drawSpeedPresetChips(float displayedSpeed, std::span<float const> presets, SubmitSpeedFn&& onSelect) {
    drawPresetChips(
        presets,
        [](float preset) {
            char buf[16]{};
            std::snprintf(buf, sizeof(buf), "%.2gx", static_cast<double>(preset));
            return std::string(buf);
        },
        [displayedSpeed](float preset) { return std::abs(displayedSpeed - preset) < 0.001f; },
        [](float preset) { return speedAccentColor(preset); },
        std::forward<SubmitSpeedFn>(onSelect)
    );
}

template <typename OnClickFn>
void drawPlayheadActionCard(
    char const*             cardId,
    int                     playheadTick,
    std::string const&      buttonLabel,
    bool                    enabled,
    property::ButtonVariant variant,
    OnClickFn&&             onClick
) {
    if (property::beginCard(cardId, "playback.refactorEditor.details.cardPlayheadKeyframe"_tr().c_str())) {
        property::textRow("playback.refactorEditor.details.tick"_tr().c_str(), formatTick(playheadTick).c_str());
        if (property::actionButton(buttonLabel.c_str(), enabled, variant, ICON_ADD_KEYFRAME)) {
            onClick();
        }
        property::endCard();
    }
}

} // namespace

bool DetailsPanel::drawSpeedKeyframe(PanelContext const& ctx) {
    auto const selectedTick = ctx.selection.selectedSpeedKeyframe();
    if (!selectedTick) {
        mSpeedKeyDragging      = false;
        mSpeedKeyDragTick      = -1;
        mSpeedBezierDragHandle = 0;
        mSpeedBezierDragTick   = -1;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const& track   = project->speedTrack;
    auto const  key     = track.keysByTick.find(*selectedTick);
    if (key == track.keysByTick.end()) {
        mSpeedKeyDragging      = false;
        mSpeedKeyDragTick      = -1;
        mSpeedBezierDragHandle = 0;
        mSpeedBezierDragTick   = -1;
        property::beginInspector(
            "playback.refactorEditor.speed.keyframeDetailsTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    int const  originalTick = key->first;
    bool const editable     = !track.locked;
    if (mSpeedKeyDragging && (!editable || mSpeedKeyDragTick != originalTick)) {
        mSpeedKeyDragging = false;
        mSpeedKeyDragTick = -1;
    }
    if (mSpeedBezierDragHandle != 0 && (!editable || mSpeedBezierDragTick != originalTick)) {
        mSpeedBezierDragHandle = 0;
    }

    float const displayedSpeed =
        (mSpeedKeyDragging && mSpeedKeyDragTick == originalTick) ? mSpeedKeyDragValue : key->second.speed;
    char speedBadge[24]{};
    std::snprintf(speedBadge, sizeof(speedBadge), "%.2fx", static_cast<double>(displayedSpeed));
    std::string const                subtitle = formatTick(originalTick) + " (#" + std::to_string(originalTick) + ")";
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kSpeedFast;
    headerOpts.badgeText       = speedBadge;
    headerOpts.badgeColor      = speedAccentColor(displayedSpeed);
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, originalTick); };
    property::beginInspector("playback.refactorEditor.speed.keyframeDetailsTitle"_tr(), subtitle, headerOpts);

    float const scale      = metrics::scale();
    float const labelWidth = measureLabelColumn({
        "playback.refactorEditor.details.tick"_tr(),
        "playback.refactorEditor.speed.speedValue"_tr(),
        "playback.refactorEditor.details.interpolation"_tr(),
        "playback.refactorEditor.details.bezierCurve"_tr(),
        "playback.refactorEditor.details.bezierControl1"_tr(),
        "playback.refactorEditor.details.bezierControl2"_tr(),
    });

    auto const submitSpeed = [&](float nextSpeed) {
        float const clamped = state::editing::model::clampSpeedKeyframeValue(nextSpeed);
        if (std::abs(clamped - key->second.speed) > 1e-5f) {
            EditorAction action{EditorActionType::SetSpeedKeyframeValue};
            action.tick       = originalTick;
            action.speedValue = clamped;
            ctx.submitAction(std::move(action));
        }
    };

    if (property::beginCard("##card-speed-params", "playback.refactorEditor.details.cardParameters"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##speed-keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int tick = originalTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##speed-key-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !track.keysByTick.contains(tick)) {
                        EditorAction action{EditorActionType::MoveSpeedKeyframe};
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        ctx.submitAction(std::move(action));
                        ctx.selection.selectSpeedKeyframe(tick);
                    }
                }
            });

            float speedInput = displayedSpeed;
            char  pctBuf[24]{};
            std::snprintf(pctBuf, sizeof(pctBuf), "%.0f%%", static_cast<double>(displayedSpeed * 100.0f));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.speed.speedValue"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(pctBuf, [&] {
                ImGui::InputFloat("##speed-key-value", &speedInput, 0.0f, 0.0f, "%.2fx");
                if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(speedInput)) {
                    submitSpeed(speedInput);
                }
            });

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();

        // Piecewise log2 speed slider centered at 1.0x covering [0.01x, 32x].
        {
            static constexpr float kSpeedKeySnapPresets[] =
                {0.05f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 4.0f, 8.0f, 16.0f, 32.0f};
            drawLogSpeedSlider(
                "##speed-key-slider",
                editable,
                key->second.speed,
                state::editing::model::MinSpeedKeyframeValue,
                state::editing::model::MaxSpeedKeyframeValue,
                state::editing::model::MinSpeedKeyframeValue,
                state::editing::model::MaxSpeedKeyframeValue,
                kSpeedKeySnapPresets,
                mSpeedKeyDragging,
                mSpeedKeyDragValue,
                submitSpeed,
                [](float sliderSpeed) {
                    char tip[48]{};
                    std::snprintf(
                        tip,
                        sizeof(tip),
                        "%.2fx (%.0f%%)",
                        static_cast<double>(sliderSpeed),
                        static_cast<double>(sliderSpeed * 100.0f)
                    );
                    return std::string(tip);
                }
            );
            if (mSpeedKeyDragging) mSpeedKeyDragTick = originalTick;
            else mSpeedKeyDragTick = -1;
        }

        // Quick speed preset chips.
        {
            static constexpr float kSpeedKeyPresets[] = {0.25f, 0.5f, 1.0f, 2.0f, 4.0f};
            drawSpeedPresetChips(displayedSpeed, kSpeedKeyPresets, submitSpeed);
        }
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mSpeedKeyDragging = false;
        mSpeedKeyDragTick = -1;
    }

    if (property::beginCard("##card-speed-transition", "playback.refactorEditor.details.cardTransition"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##speed-keyframe-curve",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int const currentInterpolation = static_cast<int>(key->second.interpolationType);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.interpolation"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            if (widgets::beginCombo(
                    "##speed-key-interpolation",
                    interpolationName(key->second.interpolationType).c_str()
                )) {
                for (int index = 0; index < 8; ++index) {
                    auto const value = static_cast<state::editing::model::CameraInterpolationType>(index);
                    if (ImGui::Selectable(interpolationName(value).c_str(), index == currentInterpolation)) {
                        EditorAction action{EditorActionType::SetSpeedKeyframeInterpolation};
                        action.tick = originalTick;
                        action.kind = index;
                        ctx.submitAction(std::move(action));
                    }
                }
                widgets::endCombo();
            }

            if (key->second.interpolationType == state::editing::model::CameraInterpolationType::CubicBezier) {
                int const prevHandle = mSpeedBezierDragHandle;
                drawBezierCurveRows(
                    "speed-bezier",
                    !editable,
                    key->second.bezierCtrl1,
                    key->second.bezierCtrl2,
                    mSpeedBezierDragHandle,
                    mSpeedBezierDraftCtrl1,
                    mSpeedBezierDraftCtrl2,
                    [&](state::editing::model::Vec2 c1, state::editing::model::Vec2 c2) {
                        EditorAction action{EditorActionType::SetSpeedKeyframeBezierControls};
                        action.tick        = originalTick;
                        action.bezierCtrl1 = c1;
                        action.bezierCtrl2 = c2;
                        ctx.submitAction(std::move(action));
                    }
                );
                if (prevHandle == 0 && mSpeedBezierDragHandle != 0) {
                    mSpeedBezierDragTick = originalTick;
                }
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mSpeedBezierDragHandle = 0;
        mSpeedBezierDragTick   = -1;
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.speed.deleteKeyframe"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::DeleteSpeedKeyframe};
        action.tick = originalTick;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawSpeedTrack(PanelContext const& ctx) {
    if (!ctx.selection.isSpeedTrackSelected()) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->speedTrack;
    if (!track.isVisible()) return false;

    char rangeBuf[48]{};
    if (!track.keysByTick.empty()) {
        float minSpeed = track.keysByTick.begin()->second.speed;
        float maxSpeed = minSpeed;
        for (auto const& [tick, kf] : track.keysByTick) {
            minSpeed = std::min(minSpeed, kf.speed);
            maxSpeed = std::max(maxSpeed, kf.speed);
        }
        std::snprintf(
            rangeBuf,
            sizeof(rangeBuf),
            "%.2fx - %.2fx",
            static_cast<double>(minSpeed),
            static_cast<double>(maxSpeed)
        );
    }

    std::string subtitle =
        std::to_string(track.keysByTick.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    if (rangeBuf[0] != '\0') {
        subtitle += " · ";
        subtitle += rangeBuf;
    }
    std::string const lockBadge = track.locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kSpeedFast;
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "speed",
            track.enabled,
            track.locked,
            [&](bool nextEnabled) {
                EditorAction action{EditorActionType::SetSpeedTrackEnabled};
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetSpeedTrackLocked};
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            }
        );
    };
    property::beginInspector("playback.refactorEditor.speed.trackDetailsTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard("##card-speed-track", "playback.refactorEditor.details.cardTrackSettings"_tr().c_str())) {
        drawWrappedHint("playback.refactorEditor.speed.curveHint"_tr());
        property::separator();
        property::textRow(
            "playback.refactorEditor.speed.keyframeCount"_tr().c_str(),
            std::to_string(track.keysByTick.size()).c_str()
        );
        if (track.keysByTick.empty()) {
            drawWrappedHint("playback.refactorEditor.speed.emptyHint"_tr());
        } else {
            property::textRow("playback.refactorEditor.speed.speedRange"_tr().c_str(), rangeBuf);
        }
        property::endCard();
    }

    int const  playheadTick = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    bool const canAdd       = !track.locked && !track.keysByTick.contains(playheadTick);
    drawPlayheadActionCard(
        "##card-speed-playhead",
        playheadTick,
        "playback.refactorEditor.speed.addKeyframeAtPlayhead"_tr(),
        canAdd,
        property::ButtonVariant::Primary,
        [&] {
            float const sampled =
                static_cast<float>(keyframe::sampleSpeedTrackAt(track, static_cast<long double>(playheadTick)));
            EditorAction action{EditorActionType::AddSpeedKeyframe};
            action.tick       = playheadTick;
            action.speedValue = state::editing::model::clampSpeedKeyframeValue(sampled);
            ctx.submitAction(std::move(action));
            ctx.commands.focusSpeedKeyframe(playheadTick);
        }
    );

    property::beginDangerFooter();
    bool const canClear = !track.locked && !track.keysByTick.empty();
    if (property::actionButton(
            "playback.refactorEditor.speed.clearKeyframes"_tr().c_str(),
            canClear,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        ctx.submitAction(EditorAction{EditorActionType::ClearSpeedKeyframes});
    }
    if (property::actionButton(
            "playback.refactorEditor.speed.removeTrack"_tr().c_str(),
            !track.locked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        ctx.submitAction(EditorAction{EditorActionType::RemoveSpeedTrack});
        ctx.selection.clear();
    }
    if (track.locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawFreezeKeyframe(PanelContext const& ctx) {
    auto const selectedTick = ctx.selection.selectedFreezeKeyframe();
    if (!selectedTick) {
        mFreezeDelayDragging = false;
        mFreezeDelayDragTick = -1;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const& track   = project->freezeTrack;
    auto const  key     = track.keysByTick.find(*selectedTick);
    if (key == track.keysByTick.end()) {
        mFreezeDelayDragging = false;
        mFreezeDelayDragTick = -1;
        property::beginInspector(
            "playback.refactorEditor.freeze.keyframeDetailsTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    int const  originalTick = key->first;
    bool const editable     = !track.locked;
    if (mFreezeDelayDragging && (!editable || !key->second.frozen || mFreezeDelayDragTick != originalTick)) {
        mFreezeDelayDragging = false;
        mFreezeDelayDragTick = -1;
    }

    std::string const                subtitle  = formatTick(originalTick) + " (#" + std::to_string(originalTick) + ")";
    std::string const                stateText = key->second.frozen ? "playback.refactorEditor.freeze.frozenState"_tr()
                                                                    : "playback.refactorEditor.freeze.unfrozenState"_tr();
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kFreezeAccent;
    headerOpts.badgeText       = stateText;
    headerOpts.badgeColor      = key->second.frozen ? theme::kFreezeAccent : theme::kSuccess;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, originalTick); };
    property::beginInspector("playback.refactorEditor.freeze.keyframeDetailsTitle"_tr(), subtitle, headerOpts);

    auto const submitFreeze = [&](bool nextFrozen, int nextDelay) {
        int const clampedDelay = state::editing::model::clampFreezeDelayTicks(nextDelay);
        if (nextFrozen != key->second.frozen || clampedDelay != key->second.frozenDelay) {
            EditorAction action{EditorActionType::SetFreezeKeyframe};
            action.tick  = originalTick;
            action.value = nextFrozen;
            action.kind  = clampedDelay;
            ctx.submitAction(std::move(action));
        }
    };

    if (property::beginCard("##card-freeze-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({"playback.refactorEditor.details.tick"_tr()});
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##freeze-keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int tick = originalTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##freeze-key-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !track.keysByTick.contains(tick)) {
                        EditorAction action{EditorActionType::MoveFreezeKeyframe};
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        ctx.submitAction(std::move(action));
                        ctx.selection.selectFreezeKeyframe(tick);
                    }
                }
            });

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    }

    if (property::beginCard("##card-freeze-params", "playback.refactorEditor.details.cardParameters"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        bool frozen = key->second.frozen;
        if (ImGui::Checkbox("playback.refactorEditor.freeze.frozen"_tr().c_str(), &frozen)) {
            submitFreeze(frozen, key->second.frozenDelay);
        }

        property::separator();
        ImGui::BeginDisabled(!key->second.frozen);
        ImGui::TextUnformatted("playback.refactorEditor.freeze.slowdownDelay"_tr().c_str());

        int const displayedDelay = (mFreezeDelayDragging && mFreezeDelayDragTick == originalTick)
                                     ? mFreezeDelayDragValue
                                     : key->second.frozenDelay;
        int       delayDraft     = displayedDelay;
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::SliderInt(
            "##freeze-delay",
            &delayDraft,
            state::editing::model::MinFreezeDelayTicks,
            state::editing::model::MaxFreezeDelayTicks,
            "%dt",
            ImGuiSliderFlags_AlwaysClamp
        );
        // Hold slider edits in a local draft so dragging commits a single undo entry on release.
        if (ImGui::IsItemActive()) {
            mFreezeDelayDragging  = true;
            mFreezeDelayDragTick  = originalTick;
            mFreezeDelayDragValue = state::editing::model::clampFreezeDelayTicks(delayDraft);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            submitFreeze(key->second.frozen, delayDraft);
        }
        if (!ImGui::IsItemActive()) {
            mFreezeDelayDragging = false;
            mFreezeDelayDragTick = -1;
        }

        {
            static constexpr int kFreezeDelayPresets[] = {0, 3, 5, 10};
            drawPresetChips<int>(
                kFreezeDelayPresets,
                [](int preset) {
                    char buf[16]{};
                    std::snprintf(buf, sizeof(buf), "%dt", preset);
                    return std::string(buf);
                },
                [displayedDelay](int preset) { return displayedDelay == preset; },
                [](int) { return theme::kFreezeAccent; },
                [&](int preset) { submitFreeze(key->second.frozen, preset); }
            );
        }

        drawWrappedHint("playback.refactorEditor.freeze.slowdownDelayHint"_tr());
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mFreezeDelayDragging = false;
        mFreezeDelayDragTick = -1;
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.freeze.deleteKeyframe"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        mFreezeDelayDragging = false;
        mFreezeDelayDragTick = -1;
        EditorAction action{EditorActionType::DeleteFreezeKeyframe};
        action.tick = originalTick;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawFreezeTrack(PanelContext const& ctx) {
    if (!ctx.selection.isFreezeTrackSelected()) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->freezeTrack;
    if (!track.isVisible()) return false;

    std::string const subtitle =
        std::to_string(track.keysByTick.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    std::string const lockBadge = track.locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kFreezeAccent;
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "freeze",
            track.enabled,
            track.locked,
            [&](bool nextEnabled) {
                EditorAction action{EditorActionType::SetFreezeTrackEnabled};
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetFreezeTrackLocked};
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            }
        );
    };
    property::beginInspector("playback.refactorEditor.freeze.trackDetailsTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard("##card-freeze-track", "playback.refactorEditor.details.cardTrackSettings"_tr().c_str())) {
        drawWrappedHint("playback.refactorEditor.freeze.trackHint"_tr());
        property::separator();
        property::textRow(
            "playback.refactorEditor.freeze.keyframeCount"_tr().c_str(),
            std::to_string(track.keysByTick.size()).c_str()
        );
        if (track.keysByTick.empty()) {
            drawWrappedHint("playback.refactorEditor.freeze.emptyHint"_tr());
        }
        property::endCard();
    }

    int const  playheadTick = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    bool const canAdd       = !track.locked && !track.keysByTick.contains(playheadTick);
    drawPlayheadActionCard(
        "##card-freeze-playhead",
        playheadTick,
        "playback.refactorEditor.freeze.addKeyframeAtPlayhead"_tr(),
        canAdd,
        property::ButtonVariant::Primary,
        [&] {
            auto const   nextIt     = track.keysByTick.upper_bound(playheadTick);
            bool const   prevFrozen = nextIt != track.keysByTick.begin() && std::prev(nextIt)->second.frozen;
            EditorAction action{EditorActionType::AddFreezeKeyframe};
            action.tick  = playheadTick;
            action.value = !prevFrozen;
            action.kind  = 0;
            ctx.submitAction(std::move(action));
            ctx.commands.focusFreezeKeyframe(playheadTick);
        }
    );

    property::beginDangerFooter();
    bool const canClear = !track.locked && !track.keysByTick.empty();
    if (property::actionButton(
            "playback.refactorEditor.freeze.clearKeyframes"_tr().c_str(),
            canClear,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        ctx.submitAction(EditorAction{EditorActionType::ClearFreezeKeyframes});
    }
    if (property::actionButton(
            "playback.refactorEditor.freeze.removeTrack"_tr().c_str(),
            !track.locked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        ctx.submitAction(EditorAction{EditorActionType::RemoveFreezeTrack});
        ctx.selection.clear();
    }
    if (track.locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawTimelapseKeyframe(PanelContext const& ctx) {
    auto const selectedTick = ctx.selection.selectedTimelapseKeyframe();
    if (!selectedTick) {
        mTimelapseTextTick.reset();
        mTimelapseTextEditing = false;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const& track   = project->timelapseTrack;
    auto const  key     = track.keysByTick.find(*selectedTick);
    if (key == track.keysByTick.end()) {
        mTimelapseTextTick.reset();
        mTimelapseTextEditing = false;
        property::beginInspector(
            "playback.refactorEditor.timelapse.keyframeDetailsTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    int const  originalTick = key->first;
    bool const editable     = !track.locked;
    if (!editable) {
        mTimelapseTextEditing = false;
    }

    auto const syncTextBuffer = [&](int tickKey, int outTicks) {
        mTimelapseTextTick = tickKey;
        mTimelapseTextBuffer.fill('\0');
        std::string const formatted = formatTick(outTicks);
        formatted.copy(mTimelapseTextBuffer.data(), mTimelapseTextBuffer.size() - 1);
    };

    std::string const                subtitle  = formatTick(originalTick) + " (#" + std::to_string(originalTick) + ")";
    std::string const                badgeText = formatTick(key->second.outputTicks);
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kTimelapseAccent;
    headerOpts.badgeText       = badgeText;
    headerOpts.badgeColor      = theme::kTimelapseAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, originalTick); };
    property::beginInspector("playback.refactorEditor.timelapse.keyframeDetailsTitle"_tr(), subtitle, headerOpts);

    auto const submitOutputTicks = [&](int nextOutputTicks) {
        int const clamped = state::editing::model::clampTimelapseOutputTicks(nextOutputTicks);
        if (clamped != key->second.outputTicks) {
            EditorAction action{EditorActionType::SetTimelapseKeyframeOutputTicks};
            action.tick          = originalTick;
            action.secondaryTick = clamped;
            ctx.submitAction(std::move(action));
        }
    };

    bool const hasPrev = key != track.keysByTick.begin();
    auto const prevIt  = hasPrev ? std::prev(key) : track.keysByTick.end();
    int const  baseOut = hasPrev ? prevIt->second.outputTicks : 0;

    if (property::beginCard("##card-timelapse-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.tick"_tr(),
            "playback.refactorEditor.timelapse.outputTime"_tr(),
            "playback.refactorEditor.timelapse.outputTicks"_tr(),
        });

        if (mTimelapseTextTick != originalTick || !mTimelapseTextEditing) {
            syncTextBuffer(originalTick, key->second.outputTicks);
        }

        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##timelapse-keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int tick = originalTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##timelapse-key-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !track.keysByTick.contains(tick)) {
                        mTimelapseTextTick.reset();
                        mTimelapseTextEditing = false;
                        EditorAction action{EditorActionType::MoveTimelapseKeyframe};
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        ctx.submitAction(std::move(action));
                        ctx.selection.selectTimelapseKeyframe(tick);
                    }
                }
            });

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.timelapse.outputTime"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputText("##timelapse-output-time", mTimelapseTextBuffer.data(), mTimelapseTextBuffer.size());
            mTimelapseTextEditing = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                if (auto const parsed = keyframe::parseTimelapseDurationTicks(mTimelapseTextBuffer.data())) {
                    submitOutputTicks(*parsed);
                    syncTextBuffer(originalTick, *parsed);
                } else {
                    syncTextBuffer(originalTick, key->second.outputTicks);
                }
            } else if (ImGui::IsItemDeactivated()) {
                mTimelapseTextEditing = false;
            }

            int outputTicks = key->second.outputTicks;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.timelapse.outputTicks"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputInt("##timelapse-output-ticks", &outputTicks, 0, 0);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                int const clamped = state::editing::model::clampTimelapseOutputTicks(outputTicks);
                submitOutputTicks(clamped);
                syncTextBuffer(originalTick, clamped);
            }

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();

        drawWrappedHint("playback.refactorEditor.timelapse.outputTimeHint"_tr());

        {
            static constexpr int kTimelapseDeltaSecPresets[] = {1, 5, 10, 30};
            ImGui::PushID("timelapse-delta-presets");
            drawPresetChips<int>(
                kTimelapseDeltaSecPresets,
                [](int sec) {
                    char buf[16]{};
                    std::snprintf(buf, sizeof(buf), "+%ds", sec);
                    return std::string(buf);
                },
                [&](int sec) {
                    int const target =
                        state::editing::model::clampTimelapseOutputTicks(baseOut + sec * widgets::kTicksPerSecond);
                    return key->second.outputTicks == target;
                },
                [](int) { return theme::kTimelapseAccent; },
                [&](int sec) {
                    int const target =
                        state::editing::model::clampTimelapseOutputTicks(baseOut + sec * widgets::kTicksPerSecond);
                    submitOutputTicks(target);
                    syncTextBuffer(originalTick, target);
                }
            );
            ImGui::PopID();
        }
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mTimelapseTextTick.reset();
        mTimelapseTextEditing = false;
    }

    if ((track.keysByTick.size() < 2 || hasPrev)
        && property::beginCard(
            "##card-timelapse-segment",
            "playback.refactorEditor.details.cardParameters"_tr().c_str()
        )) {
        if (track.keysByTick.size() < 2) {
            drawNoticeLine("playback.refactorEditor.timelapse.requiresTwoKeyframes"_tr(), theme::kWarning);
        } else if (hasPrev) {
            if (key->second.outputTicks <= prevIt->second.outputTicks) {
                drawNoticeLine("playback.refactorEditor.timelapse.invalidOrderHint"_tr(), theme::kError);
            } else {
                int const         deltaOut = key->second.outputTicks - prevIt->second.outputTicks;
                int const         deltaIn  = originalTick - prevIt->first;
                std::string const segDur   = formatTick(deltaOut) + " (" + std::to_string(deltaOut) + "t)";
                double const      rawSpeed = static_cast<double>(deltaIn) / static_cast<double>(deltaOut);
                double const      speed    = std::clamp(
                    rawSpeed,
                    state::editing::model::MinTimelapseSpeed,
                    state::editing::model::MaxTimelapseSpeed
                );
                char speedBuf[32]{};
                std::snprintf(speedBuf, sizeof(speedBuf), "%.2fx", speed);
                property::textRow("playback.refactorEditor.timelapse.segmentDuration"_tr().c_str(), segDur.c_str());
                property::textRow("playback.refactorEditor.timelapse.effectiveSpeed"_tr().c_str(), speedBuf);
            }
        }
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.timelapse.deleteKeyframe"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        mTimelapseTextTick.reset();
        mTimelapseTextEditing = false;
        EditorAction action{EditorActionType::DeleteTimelapseKeyframe};
        action.tick = originalTick;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawTimelapseTrack(PanelContext const& ctx) {
    if (!ctx.selection.isTimelapseTrackSelected()) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->timelapseTrack;
    if (!track.isVisible()) return false;

    auto const   segments   = keyframe::collectTimelapseSegments(track);
    size_t const validCount = static_cast<size_t>(std::ranges::count_if(segments, &keyframe::TimelapseSegment::valid));

    std::string const subtitle =
        std::to_string(track.keysByTick.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr() + " · "
        + "playback.refactorEditor.timelapse.validSegments"_tr() + " " + std::to_string(validCount);
    std::string const lockBadge = track.locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kTimelapseAccent;
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "timelapse",
            track.enabled,
            track.locked,
            [&](bool nextEnabled) {
                EditorAction action{EditorActionType::SetTimelapseTrackEnabled};
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetTimelapseTrackLocked};
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            }
        );
    };
    property::beginInspector("playback.refactorEditor.timelapse.trackDetailsTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard(
            "##card-timelapse-track",
            "playback.refactorEditor.details.cardTrackSettings"_tr().c_str()
        )) {
        drawWrappedHint("playback.refactorEditor.timelapse.trackHint"_tr());
        if (keyframe::hasActiveTimelapseTrack(*project)) {
            drawNoticeLine("playback.refactorEditor.timelapse.overrideNotice"_tr(), theme::kWarning, ICON_INFO);
        }
        property::separator();
        property::textRow(
            "playback.refactorEditor.timelapse.keyframeCount"_tr().c_str(),
            std::to_string(track.keysByTick.size()).c_str()
        );
        property::textRow(
            "playback.refactorEditor.timelapse.validSegments"_tr().c_str(),
            std::to_string(validCount).c_str()
        );
        if (track.keysByTick.empty()) {
            drawWrappedHint("playback.refactorEditor.timelapse.emptyHint"_tr());
        } else if (track.keysByTick.size() == 1) {
            drawNoticeLine("playback.refactorEditor.timelapse.requiresTwoKeyframes"_tr(), theme::kWarning);
        }
        property::endCard();
    }

    int const  playheadTick = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    bool const canAdd       = !track.locked && !track.keysByTick.contains(playheadTick);
    drawPlayheadActionCard(
        "##card-timelapse-playhead",
        playheadTick,
        "playback.refactorEditor.timelapse.addKeyframeAtPlayhead"_tr(),
        canAdd,
        property::ButtonVariant::Primary,
        [&] {
            EditorAction action{EditorActionType::AddTimelapseKeyframe};
            action.tick          = playheadTick;
            action.secondaryTick = keyframe::suggestTimelapseOutputTicks(track, playheadTick);
            ctx.submitAction(std::move(action));
            ctx.commands.focusTimelapseKeyframe(playheadTick);
        }
    );

    property::beginDangerFooter();
    bool const canClear = !track.locked && !track.keysByTick.empty();
    if (property::actionButton(
            "playback.refactorEditor.timelapse.clearKeyframes"_tr().c_str(),
            canClear,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        ctx.submitAction(EditorAction{EditorActionType::ClearTimelapseKeyframes});
    }
    if (property::actionButton(
            "playback.refactorEditor.timelapse.removeTrack"_tr().c_str(),
            !track.locked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        ctx.submitAction(EditorAction{EditorActionType::RemoveTimelapseTrack});
        ctx.selection.clear();
    }
    if (track.locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawTimeOfDayKeyframes(PanelContext const& ctx) {
    auto const ticks = ctx.selection.selectedTimeOfDayKeyframes();
    if (ticks.size() <= 1) return false;

    mTimeOfDayKeyDragging      = false;
    mTimeOfDayKeyDragTick      = -1;
    mTimeOfDayBezierDragHandle = 0;
    mTimeOfDayBezierDragTick   = -1;

    auto const  project  = ctx.state.project;
    auto const& track    = project->timeOfDayTrack;
    bool const  editable = !track.locked;

    std::vector<int>   validTicks;
    std::optional<int> sharedInterp;
    bool               mixedInterp = false;
    validTicks.reserve(ticks.size());
    for (int const tick : ticks) {
        auto const it = track.keysByTick.find(tick);
        if (it == track.keysByTick.end()) continue;
        validTicks.push_back(tick);
        int const interp = static_cast<int>(it->second.interpolationType);
        if (!sharedInterp) sharedInterp = interp;
        else if (*sharedInterp != interp) mixedInterp = true;
    }

    if (validTicks.empty()) {
        property::beginInspector(
            "playback.refactorEditor.timeOfDay.keyframesTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    std::string const subtitle =
        std::to_string(validTicks.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    std::string const                countBadge = std::to_string(validTicks.size());
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kTimeOfDayAccent;
    headerOpts.badgeText   = countBadge;
    headerOpts.badgeColor  = theme::kTimeOfDayAccent;
    property::beginInspector("playback.refactorEditor.timeOfDay.keyframesTitle"_tr(), subtitle, headerOpts);

    std::string const     scopeText = "playback.refactorEditor.details.scopeAll"_tr(validTicks.size());
    property::CardOptions curveOpts{};
    curveOpts.badgeText  = scopeText.c_str();
    curveOpts.badgeColor = theme::kTimeOfDayAccent;
    if (property::beginCard(
            "##card-tod-batch-curve",
            "playback.refactorEditor.details.cardBatchCurve"_tr().c_str(),
            curveOpts
        )) {
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.interpolation"_tr(),
        });

        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##tod-batch-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.interpolation"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            std::string const preview =
                mixedInterp || !sharedInterp
                    ? "playback.refactorEditor.details.mixed"_tr()
                    : interpolationName(static_cast<state::editing::model::CameraInterpolationType>(*sharedInterp));
            if (widgets::beginCombo("##tod-batch-interpolation", preview.c_str())) {
                for (int index = 0; index < 8; ++index) {
                    auto const value = static_cast<state::editing::model::CameraInterpolationType>(index);
                    if (ImGui::Selectable(interpolationName(value).c_str(), !mixedInterp && sharedInterp == index)) {
                        EditorAction action{EditorActionType::SetTimeOfDayKeyframesInterpolation};
                        action.ticks = validTicks;
                        action.kind  = index;
                        ctx.submitAction(std::move(action));
                    }
                }
                widgets::endCombo();
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteKeyframes"_tr(validTicks.size()).c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::RemoveTimeOfDayKeyframes};
        action.ticks = validTicks;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawTimeOfDayKeyframe(PanelContext const& ctx) {
    auto const selectedTick = ctx.selection.selectedTimeOfDayKeyframe();
    if (!selectedTick) {
        mTimeOfDayKeyDragging      = false;
        mTimeOfDayKeyDragTick      = -1;
        mTimeOfDayBezierDragHandle = 0;
        mTimeOfDayBezierDragTick   = -1;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const& track   = project->timeOfDayTrack;
    auto const  key     = track.keysByTick.find(*selectedTick);
    if (key == track.keysByTick.end()) {
        mTimeOfDayKeyDragging      = false;
        mTimeOfDayKeyDragTick      = -1;
        mTimeOfDayBezierDragHandle = 0;
        mTimeOfDayBezierDragTick   = -1;
        property::beginInspector(
            "playback.refactorEditor.timeOfDay.keyframeTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    int const  originalTick = key->first;
    bool const editable     = !track.locked;
    if (mTimeOfDayKeyDragging && (!editable || mTimeOfDayKeyDragTick != originalTick)) {
        mTimeOfDayKeyDragging = false;
        mTimeOfDayKeyDragTick = -1;
    }
    if (mTimeOfDayBezierDragHandle != 0 && (!editable || mTimeOfDayBezierDragTick != originalTick)) {
        mTimeOfDayBezierDragHandle = 0;
    }

    int const         displayedTimeOfDay = (mTimeOfDayKeyDragging && mTimeOfDayKeyDragTick == originalTick)
                                             ? mTimeOfDayKeyDragValue
                                             : key->second.timeOfDay;
    std::string const subtitle           = formatTick(originalTick) + " (#" + std::to_string(originalTick) + ")";
    std::string const clockText          = formatMinecraftClock(displayedTimeOfDay);
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kTimeOfDayAccent;
    headerOpts.badgeText       = clockText;
    headerOpts.badgeColor      = theme::kTimeOfDayAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, originalTick); };
    property::beginInspector("playback.refactorEditor.timeOfDay.keyframeTitle"_tr(), subtitle, headerOpts);

    float const scale      = metrics::scale();
    float const labelWidth = measureLabelColumn({
        "playback.refactorEditor.details.tick"_tr(),
        "playback.refactorEditor.timeOfDay.valueLabel"_tr(),
        "playback.refactorEditor.timeOfDay.clockLabel"_tr(),
        "playback.refactorEditor.details.interpolation"_tr(),
        "playback.refactorEditor.details.bezierCurve"_tr(),
        "playback.refactorEditor.details.bezierControl1"_tr(),
        "playback.refactorEditor.details.bezierControl2"_tr(),
    });

    auto const submitTimeOfDay = [&](int nextTicks) {
        int const clamped = state::editing::model::clampTimeOfDayTicks(nextTicks);
        if (clamped != key->second.timeOfDay) {
            EditorAction action{EditorActionType::SetTimeOfDayKeyframeValue};
            action.tick          = originalTick;
            action.secondaryTick = clamped;
            ctx.submitAction(std::move(action));
        }
    };

    if (property::beginCard("##card-tod-params", "playback.refactorEditor.details.cardParameters"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##tod-keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int tick = originalTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##tod-key-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !track.keysByTick.contains(tick)) {
                        mTimeOfDayKeyDragging      = false;
                        mTimeOfDayKeyDragTick      = -1;
                        mTimeOfDayBezierDragHandle = 0;
                        mTimeOfDayBezierDragTick   = -1;
                        EditorAction action{EditorActionType::MoveTimeOfDayKeyframe};
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        ctx.submitAction(std::move(action));
                        ctx.selection.selectTimeOfDayKeyframe(tick);
                    }
                }
            });

            int timeInput = displayedTimeOfDay;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeOfDay.valueLabel"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::DragInt(
                    "##tod-key-value",
                    &timeInput,
                    40.0f,
                    state::editing::model::MinTimeOfDayTicks,
                    state::editing::model::MaxTimeOfDayTicks,
                    "%d",
                    ImGuiSliderFlags_AlwaysClamp
                )) {
                if (ImGui::IsItemActive()) {
                    mTimeOfDayKeyDragging  = true;
                    mTimeOfDayKeyDragTick  = originalTick;
                    mTimeOfDayKeyDragValue = state::editing::model::clampTimeOfDayTicks(timeInput);
                }
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                mTimeOfDayKeyDragging = false;
                mTimeOfDayKeyDragTick = -1;
                submitTimeOfDay(timeInput);
            } else if (!ImGui::IsItemActive() && mTimeOfDayKeyDragging && mTimeOfDayKeyDragTick == originalTick) {
                mTimeOfDayKeyDragging = false;
                mTimeOfDayKeyDragTick = -1;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeOfDay.clockLabel"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(clockText.c_str());

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();

        ImGui::TextDisabled("%s", "playback.refactorEditor.timeOfDay.presetsLabel"_tr().c_str());
        drawTimeOfDayPresetChips("tod-key-presets", displayedTimeOfDay, submitTimeOfDay, theme::kTimeOfDayAccent);
        bool const canPlusDay = displayedTimeOfDay < state::editing::model::MaxTimeOfDayTicks;
        ImGui::BeginDisabled(!canPlusDay);
        if (property::choiceChip(
                ("playback.refactorEditor.timeOfDay.presetPlusDay"_tr() + "##tod-plus-day").c_str(),
                false,
                -1.0f,
                theme::kTimeOfDayAccent
            )) {
            submitTimeOfDay(displayedTimeOfDay + state::editing::model::DayCycleTicks);
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mTimeOfDayKeyDragging = false;
        mTimeOfDayKeyDragTick = -1;
    }

    if (property::beginCard("##card-tod-transition", "playback.refactorEditor.details.cardTransition"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##tod-keyframe-curve",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int const currentInterpolation = static_cast<int>(key->second.interpolationType);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.interpolation"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            if (widgets::beginCombo(
                    "##tod-key-interpolation",
                    interpolationName(key->second.interpolationType).c_str()
                )) {
                for (int index = 0; index < 8; ++index) {
                    auto const value = static_cast<state::editing::model::CameraInterpolationType>(index);
                    if (ImGui::Selectable(interpolationName(value).c_str(), index == currentInterpolation)) {
                        EditorAction action{EditorActionType::SetTimeOfDayKeyframeInterpolation};
                        action.tick = originalTick;
                        action.kind = index;
                        ctx.submitAction(std::move(action));
                    }
                }
                widgets::endCombo();
            }

            if (key->second.interpolationType == state::editing::model::CameraInterpolationType::CubicBezier) {
                int const prevHandle = mTimeOfDayBezierDragHandle;
                drawBezierCurveRows(
                    "tod-bezier",
                    !editable,
                    key->second.bezierCtrl1,
                    key->second.bezierCtrl2,
                    mTimeOfDayBezierDragHandle,
                    mTimeOfDayBezierDraftCtrl1,
                    mTimeOfDayBezierDraftCtrl2,
                    [&](state::editing::model::Vec2 c1, state::editing::model::Vec2 c2) {
                        EditorAction action{EditorActionType::SetTimeOfDayKeyframeBezier};
                        action.tick        = originalTick;
                        action.bezierCtrl1 = c1;
                        action.bezierCtrl2 = c2;
                        ctx.submitAction(std::move(action));
                    }
                );
                if (prevHandle == 0 && mTimeOfDayBezierDragHandle != 0) {
                    mTimeOfDayBezierDragTick = originalTick;
                }
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mTimeOfDayBezierDragHandle = 0;
        mTimeOfDayBezierDragTick   = -1;
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        mTimeOfDayKeyDragging      = false;
        mTimeOfDayKeyDragTick      = -1;
        mTimeOfDayBezierDragHandle = 0;
        mTimeOfDayBezierDragTick   = -1;
        EditorAction action{EditorActionType::RemoveTimeOfDayKeyframe};
        action.tick = originalTick;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawTimeOfDayTrack(PanelContext const& ctx) {
    if (!ctx.selection.isTimeOfDayTrackSelected()) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->timeOfDayTrack;
    if (!track.isVisible()) return false;

    std::string const subtitle =
        std::to_string(track.keysByTick.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    std::string const lockBadge = track.locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kTimeOfDayAccent;
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "tod",
            track.enabled,
            track.locked,
            [&](bool nextEnabled) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackEnabled};
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackLocked};
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            }
        );
    };
    property::beginInspector("playback.refactorEditor.timeOfDay.trackTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard("##card-tod-track", "playback.refactorEditor.details.cardTrackSettings"_tr().c_str())) {
        drawWrappedHint("playback.refactorEditor.timeOfDay.trackHint"_tr());
        if (!track.enabled) {
            drawNoticeLine("playback.refactorEditor.timeOfDay.disabledHint"_tr(), theme::kWarning, ICON_INFO);
        }
        property::separator();
        property::textRow(
            "playback.refactorEditor.timeOfDay.keyCount"_tr().c_str(),
            std::to_string(track.keysByTick.size()).c_str()
        );
        property::endCard();
    }

    int const         playheadTick     = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    auto const        existingIt       = track.keysByTick.find(playheadTick);
    bool const        hasKeyAtPlayhead = existingIt != track.keysByTick.end();
    std::string const addLabel         = hasKeyAtPlayhead ? "playback.refactorEditor.timeOfDay.replaceKeyframe"_tr()
                                                          : "playback.refactorEditor.timeOfDay.addKeyframe"_tr();
    drawPlayheadActionCard(
        "##card-tod-playhead",
        playheadTick,
        addLabel,
        !track.locked,
        hasKeyAtPlayhead ? property::ButtonVariant::Warning : property::ButtonVariant::Primary,
        [&] {
            int defaultTime = 6000;
            if (auto const evaluated = keyframe::evaluateTimeOfDayAt(track, static_cast<double>(playheadTick))) {
                defaultTime = state::editing::model::clampTimeOfDayTicks(static_cast<int>(std::llround(*evaluated)));
            } else if (project->daytimeOverrideEnabled) {
                defaultTime = state::editing::model::clampTimeOfDayTicks(project->daytimeOverrideTicks);
            }
            EditorAction action{EditorActionType::AddTimeOfDayKeyframe};
            action.tick          = playheadTick;
            action.secondaryTick = defaultTime;
            action.kind          = hasKeyAtPlayhead ? static_cast<int>(existingIt->second.interpolationType)
                                                    : static_cast<int>(state::editing::model::CameraInterpolationType::Linear);
            ctx.submitAction(std::move(action));
            ctx.commands.focusTimeOfDayKeyframe(playheadTick);
        }
    );

    property::beginDangerFooter();
    bool const canClear = !track.locked && !track.keysByTick.empty();
    if (property::actionButton(
            "playback.refactorEditor.timeOfDay.clearKeyframes"_tr().c_str(),
            canClear,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        ctx.submitAction(EditorAction{EditorActionType::ClearTimeOfDayKeyframes});
    }
    if (property::actionButton(
            "playback.refactorEditor.timeOfDay.removeTrack"_tr().c_str(),
            !track.locked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        ctx.submitAction(EditorAction{EditorActionType::RemoveTimeOfDayTrack});
        ctx.selection.clear();
    }
    if (track.locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawWeatherKeyframes(PanelContext const& ctx) {
    auto const ticks = ctx.selection.selectedWeatherKeyframes();
    if (ticks.size() <= 1) return false;

    auto const  project  = ctx.state.project;
    auto const& track    = project->weatherTrack;
    bool const  editable = !track.locked;

    std::vector<int>                                      validTicks;
    std::optional<state::editing::model::WeatherOverride> sharedMode;
    bool                                                  mixedMode = false;
    validTicks.reserve(ticks.size());
    for (int const tick : ticks) {
        auto const it = track.keysByTick.find(tick);
        if (it == track.keysByTick.end()) continue;
        validTicks.push_back(tick);
        auto const mode = it->second.weather;
        if (!sharedMode) sharedMode = mode;
        else if (*sharedMode != mode) mixedMode = true;
    }

    if (validTicks.empty()) {
        property::beginInspector(
            "playback.refactorEditor.weather.keyframesTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    std::string const subtitle =
        std::to_string(validTicks.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    std::string const                countBadge = std::to_string(validTicks.size());
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor = theme::kAccent;
    headerOpts.badgeText   = countBadge;
    headerOpts.badgeColor  = theme::kAccent;
    property::beginInspector("playback.refactorEditor.weather.keyframesTitle"_tr(), subtitle, headerOpts);

    std::string const     scopeText = "playback.refactorEditor.details.scopeAll"_tr(validTicks.size());
    property::CardOptions cardOpts{};
    cardOpts.badgeText  = scopeText.c_str();
    cardOpts.badgeColor = theme::kAccent;
    if (property::beginCard(
            "##card-weather-batch",
            "playback.refactorEditor.details.cardParameters"_tr().c_str(),
            cardOpts
        )) {
        ImGui::BeginDisabled(!editable);
        ImGui::TextDisabled("%s", "playback.refactorEditor.weather.modeLabel"_tr().c_str());
        std::optional<state::editing::model::WeatherOverride> const activeMode = mixedMode ? std::nullopt : sharedMode;
        drawWeatherModeChips("weather-batch-mode", activeMode, [&](state::editing::model::WeatherOverride mode) {
            if (activeMode && *activeMode == mode) return;
            EditorAction action{EditorActionType::SetWeatherKeyframesValue};
            action.ticks = validTicks;
            action.kind  = static_cast<int>(mode);
            ctx.submitAction(std::move(action));
        });
        ImGui::EndDisabled();
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteKeyframes"_tr(validTicks.size()).c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::RemoveWeatherKeyframes};
        action.ticks = validTicks;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawWeatherKeyframe(PanelContext const& ctx) {
    auto const selectedTick = ctx.selection.selectedWeatherKeyframe();
    if (!selectedTick) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->weatherTrack;
    auto const  key     = track.keysByTick.find(*selectedTick);
    if (key == track.keysByTick.end()) {
        property::beginInspector(
            "playback.refactorEditor.weather.keyframeTitle"_tr(),
            "playback.refactorEditor.details.keyframeMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }

    int const                        originalTick = key->first;
    bool const                       editable     = !track.locked;
    std::string const                subtitle = formatTick(originalTick) + " (#" + std::to_string(originalTick) + ")";
    std::string const                modeText = weatherModeLabel(key->second.weather);
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kAccent;
    headerOpts.badgeText       = modeText;
    headerOpts.badgeColor      = theme::kAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, originalTick); };
    property::beginInspector("playback.refactorEditor.weather.keyframeTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard("##card-weather-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.tick"_tr(),
        });
        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##weather-keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            int tick = originalTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##weather-key-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !track.keysByTick.contains(tick)) {
                        EditorAction action{EditorActionType::MoveWeatherKeyframe};
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        ctx.submitAction(std::move(action));
                        ctx.selection.selectWeatherKeyframe(tick);
                    }
                }
            });
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    }

    if (property::beginCard("##card-weather-params", "playback.refactorEditor.details.cardParameters"_tr().c_str())) {
        ImGui::BeginDisabled(!editable);
        ImGui::TextDisabled("%s", "playback.refactorEditor.weather.modeLabel"_tr().c_str());
        drawWeatherModeChips("weather-key-mode", key->second.weather, [&](state::editing::model::WeatherOverride mode) {
            if (key->second.weather != mode) {
                EditorAction action{EditorActionType::SetWeatherKeyframeValue};
                action.tick = originalTick;
                action.kind = static_cast<int>(mode);
                ctx.submitAction(std::move(action));
            }
        });
        ImGui::EndDisabled();
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::RemoveWeatherKeyframe};
        action.tick = originalTick;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawWeatherTrack(PanelContext const& ctx) {
    if (!ctx.selection.isWeatherTrackSelected()) return false;

    auto const  project = ctx.state.project;
    auto const& track   = project->weatherTrack;
    if (!track.isVisible()) return false;

    std::string const subtitle =
        std::to_string(track.keysByTick.size()) + " " + "playback.refactorEditor.details.keyframesLabel"_tr();
    std::string const lockBadge = track.locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.accentColor     = theme::kAccent;
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "weather",
            track.enabled,
            track.locked,
            [&](bool nextEnabled) {
                EditorAction action{EditorActionType::SetWeatherTrackEnabled};
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetWeatherTrackLocked};
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            }
        );
    };
    property::beginInspector("playback.refactorEditor.weather.trackTitle"_tr(), subtitle, headerOpts);

    if (property::beginCard("##card-weather-track", "playback.refactorEditor.details.cardTrackSettings"_tr().c_str())) {
        drawWrappedHint("playback.refactorEditor.weather.trackHint"_tr());
        if (!track.enabled) {
            drawNoticeLine("playback.refactorEditor.weather.disabledHint"_tr(), theme::kWarning, ICON_INFO);
        }
        property::separator();
        property::textRow(
            "playback.refactorEditor.weather.keyCount"_tr().c_str(),
            std::to_string(track.keysByTick.size()).c_str()
        );
        property::endCard();
    }

    int const         playheadTick     = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    auto const        existingIt       = track.keysByTick.find(playheadTick);
    bool const        hasKeyAtPlayhead = existingIt != track.keysByTick.end();
    std::string const addLabel         = hasKeyAtPlayhead ? "playback.refactorEditor.weather.replaceKeyframe"_tr()
                                                          : "playback.refactorEditor.weather.addKeyframeAtPlayhead"_tr();
    drawPlayheadActionCard(
        "##card-weather-playhead",
        playheadTick,
        addLabel,
        !track.locked,
        hasKeyAtPlayhead ? property::ButtonVariant::Warning : property::ButtonVariant::Primary,
        [&] {
            if (hasKeyAtPlayhead) {
                ctx.selection.selectWeatherKeyframe(playheadTick);
            } else {
                auto defaultWeather = state::editing::model::WeatherOverride::Rain;
                if (auto const evaluated = keyframe::evaluateWeatherAt(track, static_cast<double>(playheadTick))) {
                    defaultWeather = *evaluated;
                } else if (project->weatherOverride != state::editing::model::WeatherOverride::Recorded) {
                    defaultWeather = project->weatherOverride;
                }
                EditorAction action{EditorActionType::AddWeatherKeyframe};
                action.tick = playheadTick;
                action.kind = static_cast<int>(defaultWeather);
                ctx.submitAction(std::move(action));
            }
            ctx.commands.focusWeatherKeyframe(playheadTick);
        }
    );

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.weather.removeTrack"_tr().c_str(),
            !track.locked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        ctx.submitAction(EditorAction{EditorActionType::RemoveWeatherTrack});
        ctx.selection.clear();
    }
    if (track.locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

} // namespace playback::editor::ui
