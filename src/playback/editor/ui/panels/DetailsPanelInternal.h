#pragma once

#include "DetailsPanel.h"
#include "InspectorCards.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui::details_detail {

using widgets::formatTick;

[[nodiscard]] bool isCameraFullRangeDefault(state::editing::model::CameraEntity const& cam, int totalTicks) noexcept;

[[nodiscard]] std::string interpolationName(state::editing::model::CameraInterpolationType interpolation);

[[nodiscard]] float measureLabelColumn(std::initializer_list<std::string> labels, float minWidth = 68.0f);

bool vectorInput2(char const* id, float (&values)[2], std::array<char const*, 2> const& labels, char const* format);

[[nodiscard]] std::string formatMinecraftClock(int ticks);

[[nodiscard]] std::string weatherModeLabel(state::editing::model::WeatherOverride mode);

void drawSeekHeaderSlot(EditorFrameContext const& ctx, int tick);

void drawLockedHint();

template <typename DrawInputFn>
void drawInputWithHint(std::string const& hintText, DrawInputFn&& drawInput) {
    float const scale  = metrics::scale();
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const gap    = 6.0f * scale;
    float const hintW  = ImGui::CalcTextSize(hintText.c_str()).x;
    float const inputW = availW - hintW - gap;
    if (inputW >= 58.0f * scale) {
        ImGui::SetNextItemWidth(inputW);
        drawInput();
        ImGui::SameLine(0.0f, gap);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", hintText.c_str());
    } else {
        ImGui::SetNextItemWidth(-1.0f);
        drawInput();
        ImGui::TextDisabled("%s", hintText.c_str());
    }
}

template <typename T, typename FormatLabelFn, typename IsActiveFn, typename AccentFn, typename OnSelectFn>
void drawPresetChips(
    std::span<T const> presets,
    FormatLabelFn&&    formatLabel,
    IsActiveFn&&       isActive,
    AccentFn&&         accentFor,
    OnSelectFn&&       onSelect,
    bool               wrapRows = false
) {
    if (presets.empty()) return;
    float const  scale    = metrics::scale();
    size_t const count    = presets.size();
    float const  spacing  = 3.0f * scale;
    float        availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const  totalGap = spacing * static_cast<float>(count - 1);
    float const  chipH    = std::round(ImGui::GetFontSize() + 8.0f * scale);

    std::vector<std::string> labels(count);
    std::vector<float>       textWidths(count);
    float                    sumTextW = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        labels[i]       = formatLabel(presets[i]);
        float const tw  = ImGui::CalcTextSize(labels[i].c_str()).x;
        textWidths[i]   = tw;
        sumTextW       += tw;
    }
    float const usableW = std::max(1.0f, availW - totalGap);
    float const extra   = std::max(0.0f, usableW - sumTextW) / static_cast<float>(count);
    float const shrink  = (sumTextW > usableW && sumTextW > 1.0f) ? (usableW / sumTextW) : 1.0f;

    // Wrapped rows keep each label at its natural width plus padding and stretch every row to the inner edge.
    std::vector<float> widths(count);
    std::vector<bool>  rowStart(count);
    if (wrapRows) {
        float const padX  = 8.0f * scale;
        float const inner = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
        float const rowR  = std::min(ImGui::GetCursorScreenPos().x + availW, inner);
        availW            = std::max(1.0f, rowR - ImGui::GetCursorScreenPos().x);
        size_t first      = 0;
        while (first < count) {
            size_t last = first;
            float  used = textWidths[first] + padX * 2.0f;
            while (last + 1 < count && used + spacing + textWidths[last + 1] + padX * 2.0f <= availW) {
                ++last;
                used += spacing + textWidths[last] + padX * 2.0f;
            }
            float const rowExtra = std::max(0.0f, availW - used) / static_cast<float>(last - first + 1);
            float       x        = rowR - availW;
            for (size_t i = first; i <= last; ++i) {
                float const right = i == last ? rowR : std::round(x + textWidths[i] + padX * 2.0f + rowExtra);
                widths[i]         = std::max(1.0f, right - x);
                x                 = right + spacing;
            }
            rowStart[first] = true;
            first           = last + 1;
        }
    }

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {spacing, spacing});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    for (size_t i = 0; i < count; ++i) {
        if (i > 0 && !(wrapRows && rowStart[i])) ImGui::SameLine();
        auto const& preset       = presets[i];
        bool const  active       = isActive(preset);
        ImU32 const presetAccent = accentFor(preset);
        float const targetW      = textWidths[i] * shrink + extra;
        float const w            = wrapRows         ? widths[i]
                                 : (i == count - 1) ? std::max(1.0f, ImGui::GetContentRegionAvail().x)
                                                    : std::round(targetW);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, theme::withAlpha(presetAccent, 0x44));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::withAlpha(presetAccent, 0x5c));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::withAlpha(presetAccent, 0x70));
            ImGui::PushStyleColor(ImGuiCol_Border, presetAccent);
            ImGui::PushStyleColor(ImGuiCol_Text, presetAccent);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonActive);
            ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonSubtleBorder);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
        }
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Button(labels[i].c_str(), {w, chipH})) {
            onSelect(preset);
        }
        ImGui::PopID();
        ImGui::PopStyleColor(5);
    }
    ImGui::PopStyleVar(4);
}

template <typename SubmitTicksFn>
void drawTimeOfDayPresetChips(
    char const*     idPrefix,
    int             displayedTicks,
    SubmitTicksFn&& onSelect,
    ImU32           accent = theme::kAccent
) {
    using namespace playback::i18n::literals;
    struct TimePreset {
        int         ticks;
        std::string label;
    };
    std::array const presets{
        TimePreset{0,     "playback.refactorEditor.timeOfDay.presetSunrise"_tr() },
        TimePreset{6000,  "playback.refactorEditor.timeOfDay.presetNoon"_tr()    },
        TimePreset{12000, "playback.refactorEditor.timeOfDay.presetSunset"_tr()  },
        TimePreset{18000, "playback.refactorEditor.timeOfDay.presetMidnight"_tr()},
    };
    ImGui::PushID(idPrefix);
    drawPresetChips<TimePreset>(
        presets,
        [](TimePreset const& preset) { return preset.label; },
        [displayedTicks](TimePreset const& preset) { return displayedTicks == preset.ticks; },
        [accent](TimePreset const&) { return accent; },
        [&](TimePreset const& preset) { onSelect(preset.ticks); }
    );
    ImGui::PopID();
}

template <typename SubmitWeatherFn>
void drawWeatherModeChips(
    char const*                                           idPrefix,
    std::optional<state::editing::model::WeatherOverride> activeMode,
    SubmitWeatherFn&&                                     onSelect,
    ImU32                                                 accent  = theme::kAccent,
    int                                                   columns = 0
) {
    using Mode = state::editing::model::WeatherOverride;
    static constexpr std::array kWeatherModes{
        Mode::Recorded,
        Mode::Clear,
        Mode::Overcast,
        Mode::Rain,
        Mode::Snow,
        Mode::Thunder,
    };
    float const scale  = metrics::scale();
    float const gap    = 4.0f * scale;
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    int const   cols   = columns > 0 ? columns : (availW >= 200.0f * scale ? 3 : 2);
    float const cellW  = std::max(1.0f, (availW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
    ImGui::PushID(idPrefix);
    for (int i = 0; i < static_cast<int>(kWeatherModes.size()); ++i) {
        auto const mode = kWeatherModes[static_cast<size_t>(i)];
        int const  col  = i % cols;
        if (col > 0) ImGui::SameLine(0.0f, gap);
        float const w        = (col == cols - 1) ? -1.0f : std::floor(cellW);
        bool const  selected = activeMode.has_value() && *activeMode == mode;
        ImGui::PushID(static_cast<int>(mode));
        if (property::choiceChip(weatherModeLabel(mode).c_str(), selected, w, accent)) {
            onSelect(mode);
        }
        ImGui::PopID();
    }
    ImGui::PopID();
}

template <typename CommitBezierFn>
void drawBezierCurveRows(
    char const*                  idPrefix,
    bool                         locked,
    state::editing::model::Vec2  keyCtrl1,
    state::editing::model::Vec2  keyCtrl2,
    int&                         dragHandle,
    state::editing::model::Vec2& draftCtrl1,
    state::editing::model::Vec2& draftCtrl2,
    CommitBezierFn&&             onCommit
) {
    using namespace playback::i18n::literals;
    auto ctrl1 = dragHandle != 0 ? draftCtrl1 : keyCtrl1;
    auto ctrl2 = dragHandle != 0 ? draftCtrl2 : keyCtrl2;
    ctrl1.x    = std::clamp(ctrl1.x, 0.0f, 1.0f);
    ctrl1.y    = std::clamp(ctrl1.y, 0.0f, 1.0f);
    ctrl2.x    = std::clamp(ctrl2.x, 0.0f, 1.0f);
    ctrl2.y    = std::clamp(ctrl2.y, 0.0f, 1.0f);

    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.bezierCurve"_tr().c_str());
    ImGui::TableNextColumn();
    {
        float const  uiScale  = metrics::scale();
        float const  availW   = std::max(64.0f, ImGui::GetContentRegionAvail().x);
        float const  boxH     = std::clamp(availW, 96.0f * uiScale, 140.0f * uiScale);
        float const  pad      = 8.0f * uiScale;
        ImVec2 const boxMin   = ImGui::GetCursorScreenPos();
        ImVec2 const boxMax   = {boxMin.x + availW, boxMin.y + boxH};
        ImVec2 const innerMin = {boxMin.x + pad, boxMin.y + pad};
        ImVec2 const innerMax = {boxMax.x - pad, boxMax.y - pad};
        float const  innerW   = std::max(1.0f, innerMax.x - innerMin.x);
        float const  innerH   = std::max(1.0f, innerMax.y - innerMin.y);

        auto const toScreen = [&](state::editing::model::Vec2 p) -> ImVec2 {
            return {innerMin.x + p.x * innerW, innerMax.y - p.y * innerH};
        };
        auto const fromScreen = [&](ImVec2 s) -> state::editing::model::Vec2 {
            return {
                std::clamp((s.x - innerMin.x) / innerW, 0.0f, 1.0f),
                std::clamp((innerMax.y - s.y) / innerH, 0.0f, 1.0f),
            };
        };

        std::string const canvasId = std::string("##") + idPrefix + "-canvas";
        ImGui::InvisibleButton(canvasId.c_str(), {availW, boxH});
        bool const   hovered = ImGui::IsItemHovered();
        ImVec2 const mouse   = ImGui::GetMousePos();
        ImVec2 const p0      = toScreen({0.0f, 0.0f});
        ImVec2       p1      = toScreen(ctrl1);
        ImVec2       p2      = toScreen(ctrl2);
        ImVec2 const p3      = toScreen({1.0f, 1.0f});

        auto const distSq = [](ImVec2 a, ImVec2 b) {
            float const dx = a.x - b.x;
            float const dy = a.y - b.y;
            return dx * dx + dy * dy;
        };
        float const hitR2    = (9.0f * uiScale) * (9.0f * uiScale);
        float const d1       = distSq(mouse, p1);
        float const d2       = distSq(mouse, p2);
        int         hoveredH = 0;
        if (hovered && !locked) {
            if (d1 <= hitR2 && (d1 <= d2 || d2 > hitR2)) hoveredH = 1;
            else if (d2 <= hitR2) hoveredH = 2;
        }
        if (hoveredH != 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            dragHandle = hoveredH;
            draftCtrl1 = ctrl1;
            draftCtrl2 = ctrl2;
        }
        if (dragHandle != 0) {
            if (!locked && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (dragHandle == 1) draftCtrl1 = fromScreen(mouse);
                else draftCtrl2 = fromScreen(mouse);
                ctrl1 = draftCtrl1;
                ctrl2 = draftCtrl2;
                p1    = toScreen(ctrl1);
                p2    = toScreen(ctrl2);
            } else {
                dragHandle = 0;
                if (!locked) onCommit(draftCtrl1, draftCtrl2);
            }
        }
        if (hoveredH != 0 || dragHandle != 0) {
            ImGui::SetMouseCursor(dragHandle != 0 ? theme::kCursorGrabbing : theme::kCursorGrab);
        }

        auto* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(boxMin, boxMax, theme::kInputBg, 4.0f * uiScale);
        dl->AddRect(boxMin, boxMax, theme::kBorder, 4.0f * uiScale);
        dl->AddLine(p0, p3, theme::kFineDivider, 1.0f);
        dl->AddLine(p0, p1, theme::withAlpha(theme::kTextDim, 0xb0), 1.2f * uiScale);
        dl->AddLine(p3, p2, theme::withAlpha(theme::kTextDim, 0xb0), 1.2f * uiScale);
        dl->AddBezierCubic(p0, p1, p2, p3, theme::kAccent, 2.0f * uiScale, 32);
        dl->AddCircleFilled(p0, 2.5f * uiScale, theme::kTextDim);
        dl->AddCircleFilled(p3, 2.5f * uiScale, theme::kTextDim);

        float const handleR = 4.5f * uiScale;
        ImU32 const c1Color = (dragHandle == 1 || hoveredH == 1) ? theme::kSelected : theme::kKeyframe;
        ImU32 const c2Color = (dragHandle == 2 || hoveredH == 2) ? theme::kSelected : theme::kKeyframe;
        dl->AddCircleFilled(p1, handleR, c1Color);
        dl->AddCircle(p1, handleR, theme::kKeyframeOutline, 0, 1.2f * uiScale);
        dl->AddCircleFilled(p2, handleR, c2Color);
        dl->AddCircle(p2, handleR, theme::kKeyframeOutline, 0, 1.2f * uiScale);
    }

    static constexpr std::array xyLabels{"X", "Y"};
    std::string const           c1Id  = std::string(idPrefix) + "-c1";
    float                       c1[2] = {ctrl1.x, ctrl1.y};
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.bezierControl1"_tr().c_str());
    ImGui::TableNextColumn();
    if (vectorInput2(c1Id.c_str(), c1, xyLabels, "%.2f") && std::isfinite(c1[0]) && std::isfinite(c1[1])) {
        onCommit({std::clamp(c1[0], 0.0f, 1.0f), std::clamp(c1[1], 0.0f, 1.0f)}, ctrl2);
    }

    std::string const c2Id  = std::string(idPrefix) + "-c2";
    float             c2[2] = {ctrl2.x, ctrl2.y};
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.bezierControl2"_tr().c_str());
    ImGui::TableNextColumn();
    if (vectorInput2(c2Id.c_str(), c2, xyLabels, "%.2f") && std::isfinite(c2[0]) && std::isfinite(c2[1])) {
        onCommit(ctrl1, {std::clamp(c2[0], 0.0f, 1.0f), std::clamp(c2[1], 0.0f, 1.0f)});
    }
}

template <typename OnEnabledFn, typename OnLockedFn>
void drawTrackHeaderToggles(
    char const*   idPrefix,
    bool          enabled,
    bool          locked,
    OnEnabledFn&& onEnabled,
    OnLockedFn&&  onLocked,
    bool          enabledInteractive = true
) {
    using namespace playback::i18n::literals;
    std::string const enabledId = std::string("##") + idPrefix + "-enabled";
    if (widgets::iconToggle(
            enabledId.c_str(),
            enabled ? ICON_EYE : ICON_HIDE,
            "playback.refactorEditor.details.enabled"_tr().c_str(),
            enabled,
            enabledInteractive
        )) {
        onEnabled(!enabled);
    }
    ImGui::SameLine();
    std::string const lockedId = std::string("##") + idPrefix + "-locked";
    if (widgets::iconToggle(
            lockedId.c_str(),
            ICON_LOCK,
            "playback.refactorEditor.details.locked"_tr().c_str(),
            locked
        )) {
        onLocked(!locked);
    }
}

} // namespace playback::editor::ui::details_detail
