#include "playback/editor/ui/shells/CompactTouchShell.h"

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/EditorCommandSpec.h"
#include "playback/core/ui/ThemeSpec.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr float kPi                = 3.14159265358979323846f;
constexpr float kTwoPi             = 6.28318530717958647692f;
constexpr float kDegToRad          = kPi / 180.0f;
constexpr float kBaseFlySpeed      = 10.0f; // blocks per second at 1.0x
constexpr float kFixedStripMinZoom = 0.35f;
constexpr float kFixedStripMaxZoom = 8.0f;

// Translucent obsidian glass palette matched to compact full-bleed surfaces.
constexpr ImU32 kGlassBg       = IM_COL32(15, 18, 25, 224);        // obsidian glass
constexpr ImU32 kGlassBgSheet  = IM_COL32(15, 18, 25, 242);        // bottom sheet obsidian
constexpr ImU32 kSideSheetBg   = IM_COL32(16, 19, 26, 238);        // side sheet obsidian
constexpr ImU32 kGlassRigBg    = IM_COL32(15, 18, 25, 188);        // translucent virtual camera rig
constexpr ImU32 kTrackWellBg   = IM_COL32(12, 15, 21, 224);        // recessed track well
constexpr ImU32 kGlassBorder   = IM_COL32(255, 255, 255, 24);      // crisp 1px hairline border
constexpr ImU32 kGlassBorderHi = IM_COL32(255, 255, 255, 56);      // hover/active hairline
constexpr ImU32 kGlassTopSheen = IM_COL32(255, 255, 255, 26);      // clipped 1px top specular sheen
constexpr ImU32 kSheetTopEdge  = IM_COL32(0x3d, 0x43, 0x52, 0xff); // #3D4352
constexpr ImU32 kOrangeAccent  = IM_COL32(0xff, 0x8a, 0x3d, 0xff); // #FF8A3D cinema playhead/jog accent
constexpr ImU32 kOrangeHover   = IM_COL32(0xff, 0xa8, 0x66, 0xff);
constexpr ImU32 kStepBtnHover  = IM_COL32(255, 255, 255, 20); // rgba(255,255,255,0.08)
constexpr ImU32 kStepBtnDown   = IM_COL32(255, 255, 255, 34);
constexpr ImU32 kStepIconRest  = IM_COL32(0xdc, 0xe3, 0xee, 0xff); // #DCE3EE balanced transport glyph

[[nodiscard]] constexpr core::ui::Rgba8 rgbaFromImU32(ImU32 col) noexcept {
    return core::ui::Rgba8{
        static_cast<uint8_t>((col >> IM_COL32_R_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_G_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_B_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_A_SHIFT) & 0xffu),
    };
}

[[nodiscard]] float flySpeedMultiplier(int tier) noexcept {
    switch (tier) {
    case 0:
        return 0.5f;
    case 2:
        return 2.0f;
    case 1:
    default:
        return 1.0f;
    }
}

[[nodiscard]] std::string formatSpeedTag(float speed) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%gx", static_cast<double>(speed));
    return std::string(buf);
}

[[nodiscard]] std::string formatFlySpeedTag(int tier) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%.1fx", static_cast<double>(flySpeedMultiplier(tier)));
    return std::string(buf);
}

[[nodiscard]] std::string formatAspectLabel(float ratio) {
    if (char const* preset = widgets::aspectPresetLabel(ratio)) {
        return std::string(preset);
    }
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%.2f:1", static_cast<double>(ratio));
    return std::string(buf);
}

[[nodiscard]] std::string elideText(std::string_view text, float maxWidth) {
    std::string out{text};
    if (maxWidth <= 0.0f || ImGui::CalcTextSize(out.c_str()).x <= maxWidth) return out;
    float const ellipsisW = ImGui::CalcTextSize("…").x;
    while (!out.empty() && ImGui::CalcTextSize(out.c_str()).x + ellipsisW > maxWidth) {
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();
        if (!out.empty()) out.pop_back();
    }
    return out + "…";
}

[[nodiscard]] std::string interpolationLabel(state::editing::model::CameraInterpolationType type) {
    using Type = state::editing::model::CameraInterpolationType;
    switch (type) {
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
    case Type::Smooth:
    default:
        return "playback.refactorEditor.details.interpolationType.smooth"_tr();
    }
}

[[nodiscard]] char const* cameraModeIcon(state::editing::model::CameraKeyframeMode mode) noexcept {
    using Mode = state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case Mode::FirstPerson:
        return ICON_EYE;
    case Mode::ThirdPerson:
        return ICON_USER;
    case Mode::Interpolated:
    default:
        return ICON_CAMERA;
    }
}

[[nodiscard]] core::ui::ContextStripMode
resolveContextStripMode(state::editing::model::SelectionModel const& selection) noexcept {
    if (selection.getAs<state::editing::model::SelectedKeyframe>() != nullptr || !selection.keyframes().empty()
        || selection.selectedSpeedKeyframe().has_value() || selection.selectedFreezeKeyframe().has_value()
        || selection.selectedTimelapseKeyframe().has_value() || selection.selectedTimeOfDayKeyframe().has_value()
        || !selection.selectedTimeOfDayKeyframes().empty() || selection.selectedWeatherKeyframe().has_value()
        || !selection.selectedWeatherKeyframes().empty()) {
        return core::ui::ContextStripMode::KeyframeSelected;
    }
    if (selection.getAs<state::editing::model::SelectedClip>() != nullptr
        || selection.selectedAudioClip().has_value()) {
        return core::ui::ContextStripMode::ClipSelected;
    }
    return core::ui::ContextStripMode::Global;
}

void drawFrostedPill(
    ImDrawList* drawList,
    ImVec2      minPos,
    ImVec2      maxPos,
    float       rounding,
    ImU32       fill,
    ImU32       border,
    bool        topSheen = true
) {
    core::ui::RectF const rect{minPos.x, minPos.y, maxPos.x - minPos.x, maxPos.y - minPos.y};
    if (rect.empty()) {
        return;
    }

    if (topSheen && fill == kGlassBg) {
        playback::ui::paintFrostedGlass(drawList, rect, rounding, false);
        if (border != 0 && border != kGlassBorder) {
            playback::ui::paintSurface(
                drawList,
                rect,
                core::ui::Rgba8{0, 0, 0, 0},
                rounding,
                rgbaFromImU32(border),
                1.0f
            );
        }
        return;
    }

    playback::ui::paintSurface(
        drawList,
        rect,
        rgbaFromImU32(fill),
        rounding,
        border != 0 ? rgbaFromImU32(border) : core::ui::Rgba8{0, 0, 0, 0},
        1.0f
    );
    if (topSheen && rect.w > 8.0f && rect.h > 4.0f) {
        float const inset = std::min(rounding * 0.65f, rect.w * 0.35f);
        drawList->PushClipRect({minPos.x + 1.0f, minPos.y}, {maxPos.x - 1.0f, minPos.y + 2.5f}, true);
        drawList
            ->AddLine({minPos.x + inset, minPos.y + 1.0f}, {maxPos.x - inset, minPos.y + 1.0f}, kGlassTopSheen, 1.0f);
        drawList->PopClipRect();
    }
}

void drawChevronGlyph(ImDrawList* drawList, ImVec2 center, float size, bool pointUp, ImU32 color, float dp) {
    float const  halfW = size * 0.25f;
    float const  halfH = size * 0.14f;
    float const  dir   = pointUp ? -1.0f : 1.0f;
    ImVec2 const pts[3]{
        {center.x - halfW, center.y - dir * halfH},
        {center.x,         center.y + dir * halfH},
        {center.x + halfW, center.y - dir * halfH},
    };
    drawList->AddPolyline(pts, 3, color, ImDrawFlags_None, std::max(1.4f, 1.6f * dp));
}

void drawArrowGlyph(ImDrawList* drawList, ImVec2 center, float size, bool pointUp, ImU32 color, float dp) {
    float const dir    = pointUp ? -1.0f : 1.0f;
    float const stemH  = size * 0.28f;
    float const headW  = size * 0.22f;
    float const stroke = std::max(1.6f, 1.8f * dp);
    drawList->AddLine({center.x, center.y - stemH}, {center.x, center.y + stemH}, color, stroke);
    ImVec2 const head[3]{
        {center.x - headW, center.y + dir * (stemH - headW)},
        {center.x,         center.y + dir * stemH          },
        {center.x + headW, center.y + dir * (stemH - headW)},
    };
    drawList->AddPolyline(head, 3, color, ImDrawFlags_None, stroke);
}

void drawJogIcon(ImDrawList* drawList, ImVec2 center, float radius, ImU32 color, float dp) {
    float const stroke = std::max(1.3f, 1.4f * dp);
    drawList->AddCircle(center, radius, color, 24, stroke);
    drawList->AddCircleFilled(center, std::max(1.8f, radius * 0.30f), color, 12);
    for (int i = 0; i < 4; ++i) {
        float const a = static_cast<float>(i) * (kPi * 0.5f);
        drawList->AddLine(
            {center.x + std::cos(a) * radius * 0.58f, center.y + std::sin(a) * radius * 0.58f},
            {center.x + std::cos(a) * radius * 0.92f, center.y + std::sin(a) * radius * 0.92f},
            color,
            stroke * 0.85f
        );
    }
}

struct GlassButtonStyle {
    bool  active{false};
    bool  enabled{true};
    bool  primaryBlue{false};
    bool  accentOrange{false};
    bool  dangerTone{false};
    bool  flat{false}; // transparent idle inside an outer glass island
    bool  pillShape{true};
    ImU32 statusDotColor{0};
    float customRounding{-1.0f};
};

[[nodiscard]] float
measureGlassButtonWidth(char const* label, float minWidth, bool hasIcon, float dp, bool hasTrailingDot = false) {
    bool const  hasLabel = label && *label != '\0';
    float const padX     = (hasLabel ? 10.0f : 6.0f) * dp;
    float const iconW    = hasIcon ? metrics::iconGlyph() : 0.0f;
    float const iconGap  = (hasIcon && hasLabel) ? 5.0f * dp : 0.0f;
    float const textW    = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const dotW     = (hasTrailingDot && hasLabel) ? 9.0f * dp : 0.0f;
    return std::max(minWidth, padX * 2.0f + iconW + iconGap + textW + dotW);
}

bool glassButton(
    char const*             id,
    char const*             label,
    ImVec2                  size,
    GlassButtonStyle const& style,
    float                   dp,
    char const*             icon         = nullptr,
    char const*             tooltip      = nullptr,
    bool                    allowTooltip = false,
    bool                    useJogVector = false
) {
    ImVec2 const          origin = ImGui::GetCursorScreenPos();
    core::ui::RectF const rect{origin.x, origin.y, size.x, size.y};
    auto const            res = playback::ui::interact(
        id,
        rect,
        playback::ui::InteractionOptions{.enabled = style.enabled, .advanceCursor = true}
    );
    bool const clicked = res.clicked;
    bool const hovered = res.hovered;
    bool const held    = res.held;

    ImU32           fill        = 0;
    ImU32           border      = 0;
    bool            addTopSheen = false;
    core::ui::Rgba8 overlayTint{255, 255, 255, 255};

    if (!style.enabled) {
        if (!style.flat) {
            fill   = IM_COL32(15, 18, 25, 128);
            border = IM_COL32(255, 255, 255, 16);
        }
    } else if (style.primaryBlue) {
        fill        = theme::kButtonPrimary;
        border      = theme::withAlpha(theme::kButtonPrimaryBorder, 0xb8);
        addTopSheen = true;
    } else if (style.accentOrange) {
        overlayTint = rgbaFromImU32(kOrangeAccent);
        if (style.active) {
            fill        = theme::withAlpha(kOrangeAccent, 0x42);
            border      = theme::withAlpha(kOrangeAccent, 0xd8);
            addTopSheen = true;
        } else if (!style.flat) {
            fill        = kGlassBg;
            border      = (hovered || held) ? theme::withAlpha(kOrangeAccent, 0xc0) : kGlassBorder;
            addTopSheen = true;
        }
    } else if (style.active) {
        overlayTint = rgbaFromImU32(theme::kAccent);
        fill        = theme::withAlpha(theme::kAccent, 0x38);
        border      = theme::withAlpha(theme::kAccent, 0xc8);
        addTopSheen = true;
    } else if (style.dangerTone) {
        overlayTint = rgbaFromImU32(theme::kButtonDanger);
        if (!style.flat) {
            fill   = theme::withAlpha(theme::kButtonDanger, 0x70);
            border = theme::withAlpha(theme::kButtonDangerBorder, (hovered || held) ? 0xd8 : 0x70);
        }
    } else if (!style.flat) {
        fill        = kGlassBg;
        border      = (hovered || held) ? kGlassBorderHi : kGlassBorder;
        addTopSheen = true;
    }

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  rounding = (style.customRounding >= 0.0f) ? style.customRounding
                          : style.pillShape                ? (size.y * 0.5f)
                                                           : std::round(8.0f * dp);
    ImVec2 const maxPos{origin.x + size.x, origin.y + size.y};
    if (fill != 0 || border != 0) {
        playback::ui::paintSurface(
            drawList,
            rect,
            fill != 0 ? rgbaFromImU32(fill) : core::ui::Rgba8{0, 0, 0, 0},
            rounding,
            border != 0 ? rgbaFromImU32(border) : core::ui::Rgba8{0, 0, 0, 0},
            1.0f
        );
    }
    if (style.enabled) {
        playback::ui::paintStateOverlay(drawList, rect, res.state, overlayTint, rounding);
    }
    if (addTopSheen && size.x > 8.0f && size.y > 4.0f) {
        float const inset = std::min(rounding * 0.65f, size.x * 0.35f);
        drawList->PushClipRect({origin.x + 1.0f, origin.y}, {maxPos.x - 1.0f, origin.y + 2.5f}, true);
        drawList->AddLine(
            {origin.x + inset, origin.y + 1.0f},
            {maxPos.x - inset, origin.y + 1.0f},
            style.primaryBlue ? IM_COL32(255, 255, 255, 52) : kGlassTopSheen,
            1.0f
        );
        drawList->PopClipRect();
    }

    bool const activeOrange = style.enabled && style.accentOrange && style.active;
    bool const brightText   = style.enabled && (style.primaryBlue || style.active || hovered || held);
    ImU32      textColor    = !style.enabled                            ? theme::withAlpha(theme::kTextDim, 0x80)
                            : activeOrange                              ? IM_COL32(0xff, 0xee, 0xe0, 0xff)
                            : (style.accentOrange && (hovered || held)) ? kOrangeHover
                            : style.dangerTone                          ? theme::kButtonDangerText
                            : brightText                                ? theme::kIconHighlight
                                                                        : theme::kText;
    ImU32      iconColor    = !style.enabled ? theme::withAlpha(theme::kTextDim, 0x80)
                            : activeOrange   ? IM_COL32(0xff, 0xee, 0xe0, 0xff)
                            : style.accentOrange ? (hovered || held ? kOrangeHover : theme::withAlpha(kOrangeAccent, 0xd8))
                            : style.dangerTone ? theme::kButtonDangerText
                            : brightText       ? theme::kIconHighlight
                                               : theme::kIconActive;

    bool const  hasIcon   = (icon != nullptr) || useJogVector;
    bool const  hasLabel  = label && *label != '\0';
    float const textW     = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const iconBox   = hasIcon ? metrics::iconGlyph() : 0.0f;
    float const iconGap   = (hasIcon && hasLabel) ? 5.0f * dp : 0.0f;
    float const dotRadius = 3.0f * dp;
    float const dotSlot   = (style.statusDotColor != 0 && hasLabel) ? (dotRadius * 2.0f + 5.0f * dp) : 0.0f;
    float const totalW    = iconBox + iconGap + textW + dotSlot;
    float       cursorX   = origin.x + (size.x - totalW) * 0.5f;
    float const centreY   = origin.y + size.y * 0.5f;
    float const textDrawY = hasLabel ? widgets::textYForCentre(centreY, label) : centreY;

    if (useJogVector) {
        drawJogIcon(drawList, {cursorX + iconBox * 0.5f, centreY}, iconBox * 0.42f, iconColor, dp);
        cursorX += iconBox + iconGap;
    } else if (icon != nullptr) {
        float const iconCentreY = hasLabel ? widgets::textInkCentre(textDrawY, label) : centreY;
        widgets::drawIconAtCentre(drawList, icon, {cursorX + iconBox * 0.5f, iconCentreY}, iconColor);
        cursorX += iconBox + iconGap;
    }
    if (hasLabel) {
        drawList->AddText({cursorX, textDrawY}, textColor, label);
        cursorX += textW;
    }
    if (style.statusDotColor != 0) {
        ImVec2 const dotCenter = hasLabel ? ImVec2{cursorX + 5.0f * dp + dotRadius, centreY}
                                          : ImVec2{maxPos.x - 6.0f * dp, origin.y + 6.5f * dp};
        playback::ui::paintStatusDot(drawList, dotCenter, dotRadius, rgbaFromImU32(style.statusDotColor), true);
    }

    if (allowTooltip && tooltip && *tooltip != '\0') {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

bool circularTransportButton(
    char const*         id,
    widgets::VectorIcon icon,
    float               diameter,
    bool                enabled,
    bool                primaryBlue,
    float               dp,
    char const*         tooltip      = nullptr,
    bool                allowTooltip = false
) {
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    auto const   res    = playback::ui::interact(
        id,
        core::ui::RectF{origin.x, origin.y, diameter, diameter},
        playback::ui::InteractionOptions{.enabled = enabled, .advanceCursor = true}
    );
    bool const clicked = res.clicked;
    bool const hovered = res.hovered;
    bool const held    = res.held;

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  radius   = diameter * 0.5f;
    ImVec2 const centre{origin.x + radius, origin.y + radius};

    if (primaryBlue) {
        ImU32 const fill   = !enabled ? theme::withAlpha(theme::kAccent, 0x55)
                           : held     ? theme::kButtonPrimaryActive
                           : hovered  ? theme::kButtonPrimaryHover
                                      : theme::kAccent;
        ImU32 const border = !enabled ? theme::withAlpha(theme::kButtonPrimaryBorder, 0x40)
                                      : theme::withAlpha(theme::kButtonPrimaryBorder, 0x90);
        if (enabled) {
            int const haloAlpha = held ? 0x5c : hovered ? 0x48 : 0x38;
            drawList->AddCircleFilled(centre, radius + 3.5f * dp, theme::withAlpha(theme::kAccent, haloAlpha), 36);
        }
        drawList->AddCircleFilled(centre, radius, fill, 36);
        if (enabled && radius > 4.0f) {
            drawList->PathClear();
            drawList->PathArcTo(centre, std::max(1.0f, radius - 1.0f), -kPi * 0.80f, -kPi * 0.20f, 16);
            drawList->PathStroke(IM_COL32(255, 255, 255, 68), ImDrawFlags_None, 1.15f);
        }
        drawList->AddCircle(centre, radius, border, 36, 1.0f);

        ImU32 const glyphColor = !enabled ? IM_COL32(255, 255, 255, 112) : IM_COL32(255, 255, 255, 255);
        widgets::drawVectorIcon(drawList, centre, diameter * 0.90f, glyphColor, icon);
    } else {
        if (enabled && (hovered || held)) {
            drawList->AddCircleFilled(centre, radius, held ? kStepBtnDown : kStepBtnHover, 28);
        }
        ImU32 const glyphColor = !enabled          ? theme::withAlpha(theme::kTextDim, 0x60)
                               : (hovered || held) ? IM_COL32(255, 255, 255, 255)
                                                   : kStepIconRest;
        widgets::drawVectorIcon(drawList, centre, diameter * 0.68f, glyphColor, icon);
    }

    if (allowTooltip && tooltip && *tooltip != '\0') {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

[[nodiscard]] std::optional<state::editing::model::CameraInterpolationType>
selectedInterpolationType(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (!project) return std::nullopt;
    if (auto const* kf = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
        auto const camIt =
            std::ranges::find_if(project->cameras, [&](auto const& cam) { return cam.id == kf->trackId; });
        if (camIt != project->cameras.end()) {
            auto const keyIt = camIt->keysByTick.find(kf->tick);
            if (keyIt != camIt->keysByTick.end()) {
                return keyIt->second.interpolationType;
            }
        }
    }
    if (auto const speedTick = ctx.selection.selectedSpeedKeyframe()) {
        auto const it = project->speedTrack.keysByTick.find(*speedTick);
        if (it != project->speedTrack.keysByTick.end()) return it->second.interpolationType;
    }
    if (auto const todTick = ctx.selection.selectedTimeOfDayKeyframe()) {
        auto const it = project->timeOfDayTrack.keysByTick.find(*todTick);
        if (it != project->timeOfDayTrack.keysByTick.end()) return it->second.interpolationType;
    }
    return std::nullopt;
}

void applyInterpolationToSelection(PanelContext const& ctx, int kind) {
    using playback::state::EditorAction;
    using playback::state::EditorActionType;
    auto const project = ctx.state.project;
    if (!project) return;

    auto const& multiKeys = ctx.selection.keyframes();
    if (multiKeys.size() > 1) {
        EditorAction action{EditorActionType::SetKeyframesInterpolation};
        for (auto const& key : multiKeys) {
            action.keyframeRefs.push_back({key.trackId, key.tick, std::nullopt});
        }
        action.kind = kind;
        ctx.submitAction(std::move(action));
        return;
    }
    if (auto const* kf = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
        EditorAction action{EditorActionType::SetKeyframeInterpolation};
        action.id   = kf->trackId;
        action.tick = kf->tick;
        action.kind = kind;
        ctx.submitAction(std::move(action));
        return;
    }
    if (auto const speedTick = ctx.selection.selectedSpeedKeyframe()) {
        EditorAction action{EditorActionType::SetSpeedKeyframeInterpolation};
        action.tick = *speedTick;
        action.kind = kind;
        ctx.submitAction(std::move(action));
        return;
    }
    if (auto const todKeys = ctx.selection.selectedTimeOfDayKeyframes(); todKeys.size() > 1) {
        EditorAction action{EditorActionType::SetTimeOfDayKeyframesInterpolation};
        action.ticks = todKeys;
        action.kind  = kind;
        ctx.submitAction(std::move(action));
        return;
    }
    if (auto const todTick = ctx.selection.selectedTimeOfDayKeyframe()) {
        EditorAction action{EditorActionType::SetTimeOfDayKeyframeInterpolation};
        action.tick = *todTick;
        action.kind = kind;
        ctx.submitAction(std::move(action));
    }
}

void nudgeSelectionOrPlayhead(PanelContext const& ctx, int step, int totalTicks) {
    using playback::state::EditorAction;
    using playback::state::EditorActionType;
    if (step == 0 || totalTicks <= 0) return;

    auto const project = ctx.state.project;
    if (!project) {
        ctx.commands.seekRelative(step);
        return;
    }

    auto const& multiKeys = ctx.selection.keyframes();
    if (multiKeys.size() > 1) {
        bool anyLocked = false;
        for (auto const& key : multiKeys) {
            auto const camIt =
                std::ranges::find_if(project->cameras, [&](auto const& cam) { return cam.id == key.trackId; });
            if (camIt == project->cameras.end() || camIt->locked) {
                anyLocked = true;
                break;
            }
            int const nextTick = key.tick + step;
            if (nextTick < 0 || nextTick > totalTicks) return;
        }
        if (!anyLocked) {
            EditorAction                                         action{EditorActionType::MoveCameraKeyframes};
            std::vector<state::editing::model::SelectedKeyframe> moved;
            moved.reserve(multiKeys.size());
            for (auto const& key : multiKeys) {
                action.keyframeRefs.push_back({key.trackId, key.tick, std::nullopt});
                moved.push_back({key.trackId, key.tick + step});
            }
            action.tick = step;
            ctx.submitAction(std::move(action));
            ctx.selection.setKeyframes(std::move(moved));
            ctx.commands.seekRelative(step);
            return;
        }
    }

    if (auto const* kf = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
        auto const camIt =
            std::ranges::find_if(project->cameras, [&](auto const& cam) { return cam.id == kf->trackId; });
        if (camIt != project->cameras.end() && !camIt->locked) {
            int const nextTick = std::clamp(kf->tick + step, 0, totalTicks);
            if (nextTick != kf->tick && !camIt->keysByTick.contains(nextTick)) {
                EditorAction action{EditorActionType::MoveCameraKeyframe};
                action.id            = kf->trackId;
                action.tick          = kf->tick;
                action.secondaryTick = nextTick;
                ctx.submitAction(std::move(action));
                ctx.selection.select(state::editing::model::SelectedKeyframe{kf->trackId, nextTick});
                ctx.commands.seekTo(nextTick);
                return;
            }
            return;
        }
    }

    if (auto const speedTick = ctx.selection.selectedSpeedKeyframe(); speedTick && !project->speedTrack.locked) {
        int const nextTick = std::clamp(*speedTick + step, 0, totalTicks);
        if (nextTick != *speedTick && !project->speedTrack.keysByTick.contains(nextTick)) {
            EditorAction action{EditorActionType::MoveSpeedKeyframe};
            action.tick          = *speedTick;
            action.secondaryTick = nextTick;
            ctx.submitAction(std::move(action));
            ctx.selection.selectSpeedKeyframe(nextTick);
            ctx.commands.seekTo(nextTick);
        }
        return;
    }

    if (auto const freezeTick = ctx.selection.selectedFreezeKeyframe(); freezeTick && !project->freezeTrack.locked) {
        int const nextTick = std::clamp(*freezeTick + step, 0, totalTicks);
        if (nextTick != *freezeTick && !project->freezeTrack.keysByTick.contains(nextTick)) {
            EditorAction action{EditorActionType::MoveFreezeKeyframe};
            action.tick          = *freezeTick;
            action.secondaryTick = nextTick;
            ctx.submitAction(std::move(action));
            ctx.selection.selectFreezeKeyframe(nextTick);
            ctx.commands.seekTo(nextTick);
        }
        return;
    }

    if (auto const tlTick = ctx.selection.selectedTimelapseKeyframe(); tlTick && !project->timelapseTrack.locked) {
        int const nextTick = std::clamp(*tlTick + step, 0, totalTicks);
        if (nextTick != *tlTick && !project->timelapseTrack.keysByTick.contains(nextTick)) {
            EditorAction action{EditorActionType::MoveTimelapseKeyframe};
            action.tick          = *tlTick;
            action.secondaryTick = nextTick;
            ctx.submitAction(std::move(action));
            ctx.selection.selectTimelapseKeyframe(nextTick);
            ctx.commands.seekTo(nextTick);
        }
        return;
    }

    if (auto const todTick = ctx.selection.selectedTimeOfDayKeyframe(); todTick && !project->timeOfDayTrack.locked) {
        int const nextTick = std::clamp(*todTick + step, 0, totalTicks);
        if (nextTick != *todTick && !project->timeOfDayTrack.keysByTick.contains(nextTick)) {
            EditorAction action{EditorActionType::MoveTimeOfDayKeyframe};
            action.tick          = *todTick;
            action.secondaryTick = nextTick;
            ctx.submitAction(std::move(action));
            ctx.selection.selectTimeOfDayKeyframe(nextTick);
            ctx.commands.seekTo(nextTick);
        }
        return;
    }

    if (auto const weatherTick = ctx.selection.selectedWeatherKeyframe();
        weatherTick && !project->weatherTrack.locked) {
        int const nextTick = std::clamp(*weatherTick + step, 0, totalTicks);
        if (nextTick != *weatherTick && !project->weatherTrack.keysByTick.contains(nextTick)) {
            EditorAction action{EditorActionType::MoveWeatherKeyframe};
            action.tick          = *weatherTick;
            action.secondaryTick = nextTick;
            ctx.submitAction(std::move(action));
            ctx.selection.selectWeatherKeyframe(nextTick);
            ctx.commands.seekTo(nextTick);
        }
        return;
    }

    ctx.commands.seekRelative(step);
}

[[nodiscard]] std::optional<int>
findNearestKeyframeTick(state::editing::model::EditorStateExt const* project, int targetTick) {
    if (!project) return std::nullopt;
    int  bestDist = std::numeric_limits<int>::max();
    int  bestTick = -1;
    auto consider = [&](int tick) {
        int const d = std::abs(tick - targetTick);
        if (d < bestDist) {
            bestDist = d;
            bestTick = tick;
        }
    };
    for (auto const& cam : project->cameras) {
        if (!cam.enabled) continue;
        for (auto const& [tick, kf] : cam.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (project->speedTrack.enabled) {
        for (auto const& [tick, kf] : project->speedTrack.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (project->freezeTrack.enabled) {
        for (auto const& [tick, kf] : project->freezeTrack.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (project->timelapseTrack.enabled) {
        for (auto const& [tick, kf] : project->timelapseTrack.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (project->timeOfDayTrack.enabled) {
        for (auto const& [tick, kf] : project->timeOfDayTrack.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (project->weatherTrack.enabled) {
        for (auto const& [tick, kf] : project->weatherTrack.keysByTick) {
            (void)kf;
            consider(tick);
        }
    }
    if (bestTick < 0) return std::nullopt;
    return bestTick;
}

} // namespace

void CompactTouchShell::draw(ReplayEditor& editor, PanelContext const& ctx) {
    ImGuiIO const& io          = ImGui::GetIO();
    ImVec2 const   displaySize = io.DisplaySize;
    if (displaySize.x <= 1.0f || displaySize.y <= 1.0f) return;

    // 1. Bidirectional sync & mutual exclusivity between SideSheet, MultiTrack BottomSheet, Jog Wheel, and Focus Clean.
    auto setFocusCleanMode = [&](bool enabled) {
        if (enabled) {
            bool const wasActive            = mFocusCleanMode;
            mFocusCleanMode                 = true;
            mMultiTrackOpen                 = false;
            editor.mCompactTimelineExpanded = false;
            mJogWheelOpen                   = false;
            ctx.commands.setInspectorDrawerOpen(false);
            if (!ctx.commands.isViewportMaximized()) ctx.commands.toggleViewportMaximized();
            if (!wasActive) {
                if (ctx.uiMetrics.isTouch() && !ctx.state.followingRecordedPlayer
                    && ctx.commands.isAutoPreviewEnabled()) {
                    mRestoreAutoPreviewOnExit  = true;
                    mUserToggledPreviewInFocus = false;
                    ctx.commands.setAutoPreviewEnabled(false);
                } else {
                    mRestoreAutoPreviewOnExit  = false;
                    mUserToggledPreviewInFocus = false;
                }
            }
        } else {
            bool const wasActive = mFocusCleanMode;
            mFocusCleanMode      = false;
            if (ctx.commands.isViewportMaximized()) ctx.commands.toggleViewportMaximized();
            if (wasActive && mRestoreAutoPreviewOnExit && !mUserToggledPreviewInFocus) {
                ctx.commands.setAutoPreviewEnabled(true);
            }
            mRestoreAutoPreviewOnExit  = false;
            mUserToggledPreviewInFocus = false;
        }
    };

    bool const externalMaximized = ctx.commands.isViewportMaximized();
    if (externalMaximized && !mPrevExternalMaximized && !mFocusCleanMode) {
        setFocusCleanMode(true);
    } else if (!externalMaximized && mPrevExternalMaximized && mFocusCleanMode) {
        setFocusCleanMode(false);
    }

    if (editor.mInspectorDrawerOpen && !mPrevInspectorOpen) {
        mMultiTrackOpen = false;
        mJogWheelOpen   = false;
        if (mFocusCleanMode) setFocusCleanMode(false);
    }

    if (editor.mCompactTimelineExpanded && !mPrevTimelineExpanded) {
        if (mFocusCleanMode) setFocusCleanMode(false);
        mMultiTrackOpen = true;
        mJogWheelOpen   = false;
        ctx.commands.setInspectorDrawerOpen(false);
    } else if (!editor.mCompactTimelineExpanded && mPrevTimelineExpanded) {
        mMultiTrackOpen = false;
    }

    // Defensive exclusivity guard in case multiple flags were active simultaneously.
    if (mFocusCleanMode) {
        mMultiTrackOpen = false;
        mJogWheelOpen   = false;
        if (editor.mInspectorDrawerOpen) ctx.commands.setInspectorDrawerOpen(false);
    } else if (editor.mInspectorDrawerOpen) {
        mMultiTrackOpen = false;
        mJogWheelOpen   = false;
    } else if (mMultiTrackOpen) {
        mJogWheelOpen = false;
    }

    bool const popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    if (!popupOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (mFocusCleanMode) {
            setFocusCleanMode(false);
            widgets::consumeEscape();
        } else if (mJogWheelOpen) {
            mJogWheelOpen = false;
            widgets::consumeEscape();
        } else if (editor.mInspectorDrawerOpen) {
            ctx.commands.setInspectorDrawerOpen(false);
            widgets::consumeEscape();
        } else if (mMultiTrackOpen) {
            mMultiTrackOpen = false;
            widgets::consumeEscape();
        }
    }

    editor.mCompactTimelineExpanded = mMultiTrackOpen;

    auto openInspectorPage = [&](InspectorPage page) {
        if (mFocusCleanMode) setFocusCleanMode(false);
        editor.mDetailsPanel.setActivePage(page);
        ctx.commands.setInspectorDrawerOpen(true);
        mMultiTrackOpen                 = false;
        mJogWheelOpen                   = false;
        editor.mCompactTimelineExpanded = false;
    };
    auto toggleInspectorPage = [&](InspectorPage page) {
        if (editor.mInspectorDrawerOpen && editor.mDetailsPanel.activePage() == page) {
            ctx.commands.setInspectorDrawerOpen(false);
        } else {
            openInspectorPage(page);
        }
    };
    auto setMultiTrackOpen = [&](bool open) {
        if (open && mFocusCleanMode) setFocusCleanMode(false);
        mMultiTrackOpen                 = open;
        editor.mCompactTimelineExpanded = open;
        if (open) {
            ctx.commands.setInspectorDrawerOpen(false);
            mJogWheelOpen = false;
        }
    };
    auto setJogWheelOpen = [&](bool open) {
        if (open && mFocusCleanMode) setFocusCleanMode(false);
        mJogWheelOpen = open;
        if (open) {
            mMultiTrackOpen                 = false;
            editor.mCompactTimelineExpanded = false;
            ctx.commands.setInspectorDrawerOpen(false);
        }
    };

    // 2. Solve unified adaptive editor layout.
    core::ui::DisplayMetrics dm = ctx.displayMetrics;
    if (dm.framebufferWidth <= 0.0f || dm.framebufferHeight <= 0.0f) {
        dm.framebufferWidth  = displaySize.x;
        dm.framebufferHeight = displaySize.y;
    }

    bool const drawerOpen = editor.mInspectorDrawerOpen;

    core::ui::EditorLayoutInput layoutInput{};
    layoutInput.displayMetrics      = dm;
    layoutInput.uiMetrics           = ctx.uiMetrics;
    layoutInput.previousClass       = ctx.layoutSolution.layoutClass;
    layoutInput.inspectorOpen       = drawerOpen;
    layoutInput.multiTrackOpen      = mMultiTrackOpen;
    layoutInput.jogWheelOpen        = mJogWheelOpen;
    layoutInput.focusCleanMode      = mFocusCleanMode;
    layoutInput.inspectorWidthRatio = editor.mDetailsWidthRatio;
    layoutInput.timelineHeightRatio = editor.mTimelineHeightRatio;
    layoutInput.targetAspectRatio   = ctx.commands.videoAspectRatio();
    layoutInput.hysteresisDp        = 20.0f;

    core::ui::EditorLayoutSolution const solution = core::ui::solveEditorLayout(layoutInput);

    core::ui::RectF const safeRect =
        solution.safeRect.empty() ? core::ui::RectF{0.0f, 0.0f, displaySize.x, displaySize.y} : solution.safeRect;
    float const dp            = dm.effectiveDpi();
    float const scale         = std::max(0.85f, ctx.uiMetrics.scale > 0.25f ? ctx.uiMetrics.scale : metrics::scale());
    float const minHit        = std::max(36.0f * dp, ctx.uiMetrics.minHitSizePx);
    bool const  allowTooltips = ctx.uiMetrics.enableHoverTooltips;
    bool const  exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);

    int const  total          = std::max(0, ctx.state.totalTicks);
    int const  currentTick    = std::clamp(ctx.state.currentTick, 0, total);
    bool const canStepBack    = total > 0 && currentTick > 0;
    bool const canStepForward = total > 0 && currentTick < total;
    auto const project        = ctx.state.project;

    ImGuiWindowFlags const baseFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                                     | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGuiWindowFlags const overlayFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
                                        | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
                                        | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGuiWindowFlags const inputBlock = popupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

    editor.mShellOverlayRect = {};

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    // 3. Layer 1: Full-bleed 3D Viewport (0..displayW, 0..displayH).
    {
        bool const overlayPassthrough = ports::platformHost().traits().usesOverlayViewport && !editor.hasGameTexture();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize(displaySize);
        if (overlayPassthrough) {
            ImGui::SetNextWindowBgAlpha(0.0f);
        }
        ImGui::Begin(
            "##CompactViewportPanel",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | inputBlock
                | (overlayPassthrough ? ImGuiWindowFlags_NoBackground : ImGuiWindowFlags_None)
                | (mFocusCleanMode ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None)
        );
        editor.mViewportPanel.draw(ctx, false);
        ImGui::End();

        float const rightPreviewLimit =
            (drawerOpen && !solution.inspectorRect.empty()) ? solution.inspectorRect.x : displaySize.x;
        editor.mDetailsPanel.exportPage().setPreviewArea({0.0f, 0.0f}, displaySize, rightPreviewLimit);
    }

    // 4. Focus / Native Fly-Cam Mode: hide all chrome/dock/rig and show only a compact top-right capsule.
    if (mFocusCleanMode) {
        bool const  isTouch       = ctx.uiMetrics.isTouch();
        float const margin        = 10.0f * dp;
        float const pad           = 5.0f * dp;
        float const gap           = 6.0f * dp;
        float const maxCapW       = std::max(1.0f, safeRect.w * 0.42f);
        float const maxBtnForQuad = std::max(24.0f * dp, (maxCapW - pad * 2.0f - gap * 3.0f) * 0.25f);
        float const btnH =
            std::min(maxBtnForQuad, std::clamp(36.0f * dp, 32.0f * dp, std::min(44.0f * dp, safeRect.h * 0.25f)));
        std::string const addKeyBlocked  = ctx.commands.addCameraKeyframeBlockedReason();
        bool const        canAddKeyframe = total > 0 && addKeyBlocked.empty();
        std::string const addKeyLabel    = "playback.refactorEditor.compactShell.keyframeShort"_tr();
        std::string const addKeyTip      = (!canAddKeyframe && !addKeyBlocked.empty())
                                             ? addKeyBlocked
                                             : "playback.refactorEditor.compactShell.addKeyframeTooltip"_tr();
        bool const        autoPrevOn     = ctx.commands.isAutoPreviewEnabled();
        std::string const previewLabel   = "playback.refactorEditor.compactShell.previewToggle"_tr();
        std::string const previewTip     = "playback.refactorEditor.compactShell.previewToggleTooltip"_tr();
        std::string const exitLabel      = isTouch ? "playback.refactorEditor.compactShell.exitFlyCam"_tr()
                                                   : "playback.refactorEditor.compactShell.exitFocus"_tr();
        std::string const exitTip = isTouch ? "playback.refactorEditor.compactShell.exitFlyCamTooltip"_tr() : exitLabel;

        bool  showPreviewText = true;
        bool  showAddKeyText  = true;
        bool  showExitText    = true;
        float addKeyW         = measureGlassButtonWidth(addKeyLabel.c_str(), btnH, true, dp);
        float previewW        = measureGlassButtonWidth(previewLabel.c_str(), btnH, true, dp);
        float exitW           = measureGlassButtonWidth(exitLabel.c_str(), btnH, true, dp);
        auto  calcCapW        = [&]() { return pad * 2.0f + btnH + addKeyW + previewW + exitW + gap * 3.0f; };

        if (calcCapW() > maxCapW) {
            showPreviewText = false;
            previewW        = btnH;
        }
        if (calcCapW() > maxCapW) {
            showAddKeyText = false;
            addKeyW        = btnH;
        }
        if (calcCapW() > maxCapW) {
            showExitText = false;
            exitW        = btnH;
        }

        float const capW = calcCapW();
        float const capH = pad * 2.0f + btnH;
        float const capX = std::max(safeRect.x + margin, safeRect.right() - margin - capW);
        float const capY = safeRect.y + margin;

        ImGui::SetNextWindowPos({capX, capY});
        ImGui::SetNextWindowSize({capW, capH});
        ImGui::Begin("##CompactFocusCapsule", nullptr, overlayFlags | inputBlock);
        ImVec2 const winOrigin   = ImGui::GetWindowPos();
        editor.mShellOverlayRect = {
            {winOrigin.x,        winOrigin.y       },
            {winOrigin.x + capW, winOrigin.y + capH},
        };
        drawFrostedPill(
            ImGui::GetWindowDrawList(),
            winOrigin,
            {winOrigin.x + capW, winOrigin.y + capH},
            core::ui::concentricOuterRadius(btnH * 0.5f, pad),
            kGlassBg,
            kGlassBorder
        );

        ImGui::SetCursorPos({pad, pad});
        if (circularTransportButton(
                "##focus-play-pause",
                ctx.state.paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause,
                btnH,
                total > 0,
                true,
                dp,
                (ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                  : "playback.refactorEditor.timeline.pause"_tr())
                    .c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::TogglePause});
        }
        ImGui::SameLine(0.0f, gap);
        if (glassButton(
                "##focus-add-keyframe",
                showAddKeyText ? addKeyLabel.c_str() : "",
                {addKeyW, btnH},
                {.enabled = canAddKeyframe, .primaryBlue = canAddKeyframe, .flat = !canAddKeyframe, .pillShape = true},
                dp,
                ICON_KEYFRAME,
                addKeyTip.c_str(),
                allowTooltips
            )) {
            ctx.commands.addCameraKeyframeAtPlayhead();
        }
        ImGui::SameLine(0.0f, gap);
        if (glassButton(
                "##focus-preview-toggle",
                showPreviewText ? previewLabel.c_str() : "",
                {previewW, btnH},
                {.active = autoPrevOn, .flat = true, .pillShape = true},
                dp,
                ICON_EYE,
                previewTip.c_str(),
                allowTooltips
            )) {
            mUserToggledPreviewInFocus = true;
            ctx.commands.setAutoPreviewEnabled(!autoPrevOn);
        }
        ImGui::SameLine(0.0f, gap);
        if (glassButton(
                "##focus-exit",
                showExitText ? exitLabel.c_str() : "",
                {exitW, btnH},
                {.flat = true, .pillShape = true},
                dp,
                ICON_BACK,
                exitTip.c_str(),
                allowTooltips
            )) {
            setFocusCleanMode(false);
        }
        editor.mMenuBar.draw(ctx);
        ImGui::End();

        ImGui::PopStyleVar(2);
        mPrevInspectorOpen     = editor.mInspectorDrawerOpen;
        mPrevTimelineExpanded  = editor.mCompactTimelineExpanded;
        mPrevExternalMaximized = ctx.commands.isViewportMaximized();
        return;
    }

    // 5. Layer 2: Single-Row Translucent Floating Top Chrome with concentric pill geometry.
    float const islandTopY    = std::min(std::round(8.0f * dp), std::max(0.0f, safeRect.h * 0.04f));
    float const islandMarginX = std::round(10.0f * dp);
    float const islandPadX    = std::round(6.0f * dp);
    float const islandPadY    = std::round(4.0f * dp);
    float const innerGap      = std::round(5.0f * dp);
    float const islandGap     = std::round(8.0f * dp);
    float const islandRadius  = core::ui::concentricOuterRadius(std::round(8.0f * dp), islandPadY);
    float const islandInnerR  = core::ui::concentricInnerRadius(islandRadius, islandPadY);
    float const maxPillH      = std::max(1.0f, safeRect.h - islandTopY);
    float const pillH         = std::min(
        maxPillH,
        std::clamp(std::round(solution.topChromeRect.h - 4.0f * dp), std::round(34.0f * dp), std::round(42.0f * dp))
    );
    float const pillY           = islandTopY;
    float const topChromeBottom = safeRect.y + pillY + pillH;
    float const topChromeH      = std::min(safeRect.h, pillY + pillH + 1.0f);
    {
        ImGui::SetNextWindowPos({safeRect.x, safeRect.y});
        ImGui::SetNextWindowSize({safeRect.w, topChromeH});
        ImGui::Begin("##CompactTopChrome", nullptr, overlayFlags | inputBlock);

        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();

        float const btnH     = std::max(std::min(pillH, std::round(26.0f * dp)), pillH - islandPadY * 2.0f);
        float const btnY     = pillY + std::round((pillH - btnH) * 0.5f);
        float       iconBtnW = std::max(btnH, std::round(34.0f * dp));

        // Resolve active camera label & icon for the Right Island camera pill.
        bool const                                 following  = ctx.state.followingRecordedPlayer;
        state::editing::model::CameraEntity const* chipCamera = nullptr;
        if (project && !ctx.state.activeCameraId.empty()) {
            for (auto const& cam : project->cameras) {
                if (cam.id == ctx.state.activeCameraId) {
                    chipCamera = &cam;
                    break;
                }
            }
        }
        std::string camFullLabel = "playback.refactorEditor.compactShell.cameraFree"_tr();
        char const* camIcon      = ICON_CAMERA;
        if (following) {
            camFullLabel = ctx.state.followThirdPerson ? "playback.refactorEditor.compactShell.cameraFollow3p"_tr()
                                                       : "playback.refactorEditor.compactShell.cameraFollow1p"_tr();
            camIcon      = ctx.state.followThirdPerson ? ICON_USER : ICON_EYE;
        } else if (chipCamera) {
            camFullLabel =
                chipCamera->name.empty() ? "playback.refactorEditor.compactShell.camera"_tr() : chipCamera->name;
            if (!chipCamera->keysByTick.empty()) {
                auto it = chipCamera->keysByTick.upper_bound(currentTick);
                if (it != chipCamera->keysByTick.begin()) --it;
                camIcon = cameraModeIcon(it->second.mode);
            }
        }
        std::string const camShortLabel = elideText(camFullLabel, 72.0f * dp);

        std::string const exitLabel       = "playback.refactorEditor.compactShell.exit"_tr();
        std::string const undoLabel       = "playback.refactorEditor.compactShell.undo"_tr();
        std::string const redoLabel       = "playback.refactorEditor.compactShell.redo"_tr();
        std::string const saveLabel       = "playback.refactorEditor.compactShell.save"_tr();
        std::string const propsLabel      = "playback.refactorEditor.compactShell.properties"_tr();
        std::string const worldLabel      = "playback.refactorEditor.compactShell.world"_tr();
        bool const        hasVideoExport  = ctx.state.capabilities.videoExport;
        std::string const exportSlotLabel = hasVideoExport ? "playback.refactorEditor.compactShell.export"_tr()
                                                           : "playback.refactorEditor.compactShell.settings"_tr();
        bool const        isTouch         = ctx.uiMetrics.isTouch();
        bool              showFlyLabel    = isTouch && safeRect.w >= 480.0f * dp;
        std::string const flyCamLabel     = "playback.refactorEditor.compactShell.flyCam"_tr();
        std::string const focusTooltip    = isTouch ? "playback.refactorEditor.compactShell.flyCamTooltip"_tr()
                                                    : "playback.refactorEditor.compactShell.focusPreview"_tr();

        // Left island width: [<-] [undo] [redo] [save]
        float leftIslandW = islandPadX * 2.0f + iconBtnW * 4.0f + innerGap * 3.0f;

        // Measure right island in full-label mode vs condensed icon-only mode.
        float const camBtnFullW    = measureGlassButtonWidth(camShortLabel.c_str(), iconBtnW, true, dp);
        float const propsBtnFullW  = measureGlassButtonWidth(propsLabel.c_str(), iconBtnW, true, dp);
        float const worldBtnFullW  = measureGlassButtonWidth(worldLabel.c_str(), iconBtnW, true, dp);
        float const exportBtnFullW = measureGlassButtonWidth(exportSlotLabel.c_str(), iconBtnW, true, dp);
        float focusBtnW = showFlyLabel ? measureGlassButtonWidth(flyCamLabel.c_str(), iconBtnW, true, dp) : iconBtnW;

        float const rightFullW = islandPadX * 2.0f + camBtnFullW + propsBtnFullW + worldBtnFullW + exportBtnFullW
                               + focusBtnW + innerGap * 4.0f;
        float rightCondensedW = islandPadX * 2.0f + iconBtnW * 4.0f + focusBtnW + innerGap * 4.0f;

        // Center capsule strings.
        std::string const curTcStr     = widgets::formatTick(currentTick);
        std::string const totalTcStr   = " / " + widgets::formatTick(total);
        std::string const aspectStr    = " · " + formatAspectLabel(ctx.commands.videoAspectRatio());
        std::string const autoPrevText = "playback.refactorEditor.viewport.autoPreview"_tr();
        bool const        autoPrevOn   = ctx.commands.isAutoPreviewEnabled();

        float const curTcW     = ImGui::CalcTextSize(curTcStr.c_str()).x;
        float const totalTcW   = ImGui::CalcTextSize(totalTcStr.c_str()).x;
        float const aspectW    = ImGui::CalcTextSize(aspectStr.c_str()).x;
        float const dotSepW    = ImGui::CalcTextSize(" · ").x;
        float const dotSize    = 6.0f * dp;
        float const autoTextW  = ImGui::CalcTextSize(autoPrevText.c_str()).x;
        float const chevronW   = 10.0f * dp;
        float const centerPadX = std::round(10.0f * dp);

        float const centerFullW = centerPadX * 2.0f + curTcW + totalTcW + aspectW + dotSepW + 1.5f * dp + dotSize
                                + 7.0f * dp + autoTextW + 5.0f * dp + chevronW;
        float const centerMediumW =
            centerPadX * 2.0f + curTcW + totalTcW + aspectW + dotSepW + 1.5f * dp + dotSize + 5.0f * dp + chevronW;
        float const centerSlimW = centerPadX * 2.0f + curTcW + totalTcW + 5.0f * dp + chevronW;

        float const usableW       = std::max(1.0f, safeRect.w - islandMarginX * 2.0f);
        bool        condenseRight = (safeRect.w / dp) < 680.0f;
        if (!condenseRight && (leftIslandW + centerMediumW + rightFullW + islandGap * 2.0f > usableW)) {
            condenseRight = true;
        }
        if (condenseRight && showFlyLabel && (leftIslandW + rightCondensedW + islandGap > usableW)) {
            showFlyLabel    = false;
            focusBtnW       = iconBtnW;
            rightCondensedW = islandPadX * 2.0f + iconBtnW * 5.0f + innerGap * 4.0f;
        }
        if (condenseRight && (leftIslandW + rightCondensedW + islandGap > usableW)) {
            float const fixedOverhead = islandPadX * 4.0f + innerGap * 7.0f + islandGap;
            iconBtnW                  = std::max(std::round(22.0f * dp), std::floor((usableW - fixedOverhead) / 9.0f));
            focusBtnW                 = iconBtnW;
            leftIslandW               = islandPadX * 2.0f + iconBtnW * 4.0f + innerGap * 3.0f;
            rightCondensedW           = islandPadX * 2.0f + iconBtnW * 5.0f + innerGap * 4.0f;
        }

        char const* const focusText    = showFlyLabel ? flyCamLabel.c_str() : "";
        float const       rightIslandW = condenseRight ? rightCondensedW : rightFullW;
        float const       camBtnW      = condenseRight ? iconBtnW : camBtnFullW;
        float const       propsBtnW    = condenseRight ? iconBtnW : propsBtnFullW;
        float const       worldBtnW    = condenseRight ? iconBtnW : worldBtnFullW;
        float const       exportBtnW   = condenseRight ? iconBtnW : exportBtnFullW;

        char const* const camText    = condenseRight ? "" : camShortLabel.c_str();
        char const* const propsText  = condenseRight ? "" : propsLabel.c_str();
        char const* const worldText  = condenseRight ? "" : worldLabel.c_str();
        char const* const exportText = condenseRight ? "" : exportSlotLabel.c_str();

        // Draw Left Island.
        float const leftIslandX = islandMarginX;
        drawFrostedPill(
            drawList,
            {origin.x + leftIslandX, origin.y + pillY},
            {origin.x + leftIslandX + leftIslandW, origin.y + pillY + pillH},
            islandRadius,
            kGlassBg,
            kGlassBorder
        );

        ImGui::SetCursorPos({leftIslandX + islandPadX, btnY});
        if (glassButton(
                "##top-exit",
                "",
                {iconBtnW, btnH},
                {.flat = true, .pillShape = false, .customRounding = islandInnerR},
                dp,
                ICON_BACK,
                exitLabel.c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::StopReplay});
        }
        ImGui::SameLine(0.0f, innerGap);
        if (glassButton(
                "##top-undo",
                "",
                {iconBtnW, btnH},
                {.enabled        = ctx.state.canUndo && !exportActive,
                 .flat           = true,
                 .pillShape      = false,
                 .customRounding = islandInnerR},
                dp,
                ICON_UNDO,
                undoLabel.c_str(),
                allowTooltips
            )) {
            ctx.commands.undo();
        }
        ImGui::SameLine(0.0f, innerGap);
        if (glassButton(
                "##top-redo",
                "",
                {iconBtnW, btnH},
                {.enabled        = ctx.state.canRedo && !exportActive,
                 .flat           = true,
                 .pillShape      = false,
                 .customRounding = islandInnerR},
                dp,
                ICON_REDO,
                redoLabel.c_str(),
                allowTooltips
            )) {
            ctx.commands.redo();
        }
        ImGui::SameLine(0.0f, innerGap);
        bool const        isDirty      = ctx.state.persistence.dirty;
        ImU32 const       saveDotColor = (project != nullptr) ? (isDirty ? kOrangeAccent : theme::kSuccess) : 0;
        std::string const saveTip      = isDirty ? "playback.refactorEditor.compactShell.unsaved"_tr()
                                                 : "playback.refactorEditor.compactShell.saved"_tr();
        if (glassButton(
                "##top-save",
                "",
                {iconBtnW, btnH},
                {.enabled        = project != nullptr && !exportActive,
                 .flat           = true,
                 .pillShape      = false,
                 .statusDotColor = saveDotColor,
                 .customRounding = islandInnerR},
                dp,
                ICON_SAVE,
                saveTip.c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::SaveProject});
        }

        // Draw Right Island.
        float const leftEndX     = leftIslandX + leftIslandW;
        float const rightIslandX = std::max(leftEndX + islandGap, safeRect.w - islandMarginX - rightIslandW);
        drawFrostedPill(
            drawList,
            {origin.x + rightIslandX, origin.y + pillY},
            {origin.x + rightIslandX + rightIslandW, origin.y + pillY + pillH},
            islandRadius,
            kGlassBg,
            kGlassBorder
        );

        bool const cameraPopupOpen = ImGui::IsPopupOpen("##compact-camera-menu");
        bool const propsActive     = drawerOpen && editor.mDetailsPanel.activePage() == InspectorPage::Selection;
        bool const worldActive     = drawerOpen && editor.mDetailsPanel.activePage() == InspectorPage::World;
        bool const settingsActive  = drawerOpen && editor.mDetailsPanel.activePage() == InspectorPage::Settings;
        bool const exportActiveCh  = drawerOpen && editor.mDetailsPanel.activePage() == InspectorPage::Export;
        bool const canExport       = hasVideoExport && total > 0 && !exportActive;

        ImGui::SetCursorPos({rightIslandX + islandPadX, btnY});
        if (glassButton(
                "##top-camera",
                camText,
                {camBtnW, btnH},
                {.active         = following || chipCamera != nullptr || cameraPopupOpen,
                 .flat           = true,
                 .pillShape      = false,
                 .customRounding = islandInnerR},
                dp,
                camIcon,
                camFullLabel.c_str(),
                allowTooltips
            )) {
            widgets::openAnchoredPopup("##compact-camera-menu");
        }
        if (widgets::beginAnchoredPopup("##compact-camera-menu")) {
            float const itemH = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.85f);
            if (ImGui::Selectable(
                    "playback.refactorEditor.viewport.freeCamera"_tr().c_str(),
                    !chipCamera && !following,
                    0,
                    {0.0f, itemH}
                )) {
                if (following) {
                    playback::state::EditorAction tp{playback::state::EditorActionType::SetFollowThirdPerson};
                    tp.value = false;
                    ctx.submitAction(std::move(tp));
                    playback::state::EditorAction follow{playback::state::EditorActionType::SetFollowRecordedPlayer};
                    follow.value = false;
                    ctx.submitAction(std::move(follow));
                }
                ctx.selection.clear();
                ctx.submitAction({playback::state::EditorActionType::ClearPreviewCamera});
                ImGui::CloseCurrentPopup();
            }
            if (project && !project->cameras.empty()) {
                ImGui::Separator();
                for (auto const& camera : project->cameras) {
                    bool const        current = !following && chipCamera && chipCamera->id == camera.id;
                    std::string const optId   = camera.name + "##compact-cam-" + camera.id;
                    if (ImGui::Selectable(optId.c_str(), current, 0, {0.0f, itemH})) {
                        if (following) {
                            playback::state::EditorAction follow{
                                playback::state::EditorActionType::SetFollowRecordedPlayer
                            };
                            follow.value = false;
                            ctx.submitAction(std::move(follow));
                        }
                        ctx.selection.select(state::editing::model::SelectedCamera{camera.id});
                        playback::state::EditorAction action{playback::state::EditorActionType::SetPreviewCamera};
                        action.id = camera.id;
                        ctx.submitAction(std::move(action));
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
            if (ctx.state.replayVisible) {
                ImGui::Separator();
                if (ImGui::Selectable(
                        "playback.refactorEditor.compactShell.cameraFollow1p"_tr().c_str(),
                        following && !ctx.state.followThirdPerson,
                        0,
                        {0.0f, itemH}
                    )) {
                    if (!following) {
                        playback::state::EditorAction follow{
                            playback::state::EditorActionType::SetFollowRecordedPlayer
                        };
                        follow.value = true;
                        follow.id    = ctx.state.replaySubjectChoice;
                        ctx.submitAction(std::move(follow));
                    }
                    playback::state::EditorAction tp{playback::state::EditorActionType::SetFollowThirdPerson};
                    tp.value = false;
                    ctx.submitAction(std::move(tp));
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::Selectable(
                        "playback.refactorEditor.compactShell.cameraFollow3p"_tr().c_str(),
                        following && ctx.state.followThirdPerson,
                        0,
                        {0.0f, itemH}
                    )) {
                    if (!following) {
                        playback::state::EditorAction follow{
                            playback::state::EditorActionType::SetFollowRecordedPlayer
                        };
                        follow.value = true;
                        follow.id    = ctx.state.replaySubjectChoice;
                        ctx.submitAction(std::move(follow));
                    }
                    playback::state::EditorAction tp{playback::state::EditorActionType::SetFollowThirdPerson};
                    tp.value = true;
                    ctx.submitAction(std::move(tp));
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::Selectable(
                        "playback.refactorEditor.viewport.teleportToPlayer"_tr().c_str(),
                        false,
                        0,
                        {0.0f, itemH}
                    )) {
                    ctx.submitAction({playback::state::EditorActionType::TeleportToRecordedPlayer});
                    ImGui::CloseCurrentPopup();
                }
            }
            widgets::endAnchoredPopup();
        }

        ImGui::SameLine(0.0f, innerGap);
        ImU32 const propsDot = (!drawerOpen && ctx.selection.hasSelection()) ? theme::kSelected : 0;
        if (glassButton(
                "##top-props",
                propsText,
                {propsBtnW, btnH},
                {.active         = propsActive,
                 .flat           = true,
                 .pillShape      = false,
                 .statusDotColor = propsDot,
                 .customRounding = islandInnerR},
                dp,
                ICON_SETTINGS,
                propsLabel.c_str(),
                allowTooltips
            )) {
            toggleInspectorPage(InspectorPage::Selection);
        }

        ImGui::SameLine(0.0f, innerGap);
        if (glassButton(
                "##top-world",
                worldText,
                {worldBtnW, btnH},
                {.active = worldActive, .flat = true, .pillShape = false, .customRounding = islandInnerR},
                dp,
                ICON_WORLD,
                worldLabel.c_str(),
                allowTooltips
            )) {
            toggleInspectorPage(InspectorPage::World);
        }

        ImGui::SameLine(0.0f, innerGap);
        if (hasVideoExport) {
            if (glassButton(
                    "##top-export",
                    exportText,
                    {exportBtnW, btnH},
                    {.active         = exportActiveCh,
                     .enabled        = canExport || exportActiveCh,
                     .primaryBlue    = true,
                     .pillShape      = false,
                     .customRounding = islandInnerR},
                    dp,
                    ICON_EXPORT,
                    exportSlotLabel.c_str(),
                    allowTooltips
                )) {
                if (exportActiveCh) {
                    ctx.commands.setInspectorDrawerOpen(false);
                } else {
                    mMultiTrackOpen                 = false;
                    editor.mCompactTimelineExpanded = false;
                    mJogWheelOpen                   = false;
                    ctx.commands.openExportDialog();
                }
            }
        } else {
            if (glassButton(
                    "##top-settings",
                    exportText,
                    {exportBtnW, btnH},
                    {.active = settingsActive, .flat = true, .pillShape = false, .customRounding = islandInnerR},
                    dp,
                    ICON_SETTINGS,
                    exportSlotLabel.c_str(),
                    allowTooltips
                )) {
                toggleInspectorPage(InspectorPage::Settings);
            }
        }

        ImGui::SameLine(0.0f, innerGap);
        if (glassButton(
                "##top-focus",
                focusText,
                {focusBtnW, btnH},
                {.flat = !showFlyLabel, .pillShape = false, .customRounding = islandInnerR},
                dp,
                ICON_EYE,
                focusTooltip.c_str(),
                allowTooltips
            )) {
            setFocusCleanMode(true);
        }

        // Draw Center Capsule (clickable for Aspect / Auto Preview / Guides / Info Overlay / Camera Path / Compat).
        float const availCenterW = rightIslandX - leftEndX - islandGap * 2.0f;
        if (availCenterW >= centerSlimW) {
            bool const  showAutoText = availCenterW >= centerFullW;
            bool const  showAspect   = availCenterW >= centerMediumW;
            float const capsuleW     = showAutoText ? centerFullW : showAspect ? centerMediumW : centerSlimW;
            float const idealX       = (safeRect.w - capsuleW) * 0.5f;
            float const minX         = leftEndX + islandGap;
            float const maxX         = std::max(minX, rightIslandX - islandGap - capsuleW);
            float const capsuleX     = std::clamp(idealX, minX, maxX);

            ImVec2 const          capMin{origin.x + capsuleX, origin.y + pillY};
            ImVec2 const          capMax{capMin.x + capsuleW, capMin.y + pillH};
            core::ui::RectF const capRect{capMin.x, capMin.y, capsuleW, pillH};
            ImGui::SetCursorPos({capsuleX, pillY});
            auto const centerRes = playback::ui::interact("##compact-center-pill", capRect, {.advanceCursor = true});
            bool const centerClicked = centerRes.clicked;
            bool const centerHovered = centerRes.hovered;
            bool const centerOpen    = ImGui::IsPopupOpen("##compact-center-popover");
            if (centerClicked) {
                widgets::openAnchoredPopup("##compact-center-popover");
            }

            drawFrostedPill(
                drawList,
                capMin,
                capMax,
                islandRadius,
                centerOpen ? IM_COL32(0x1f, 0x25, 0x32, 0xea) : kGlassBg,
                (centerHovered || centerOpen) ? kGlassBorderHi : kGlassBorder
            );
            playback::ui::paintStateOverlay(
                drawList,
                capRect,
                centerRes.state,
                core::ui::Rgba8{255, 255, 255, 255},
                islandRadius
            );

            float const centreY = capMin.y + pillH * 0.5f;
            float       cx      = capMin.x + centerPadX;
            drawList
                ->AddText({cx, widgets::textYForCentre(centreY, curTcStr.c_str())}, kOrangeAccent, curTcStr.c_str());
            cx += curTcW;
            drawList->AddText(
                {cx, widgets::textYForCentre(centreY, totalTcStr.c_str())},
                theme::kTextDim,
                totalTcStr.c_str()
            );
            cx += totalTcW;

            if (showAspect) {
                drawList->AddText(
                    {cx, widgets::textYForCentre(centreY, aspectStr.c_str())},
                    theme::kText,
                    aspectStr.c_str()
                );
                cx += aspectW;
                drawList->AddText({cx, widgets::textYForCentre(centreY, " · ")}, theme::kTextDim, " · ");
                cx                 += dotSepW;
                cx                 += 1.5f * dp;
                ImU32 const dotCol  = autoPrevOn ? theme::kSuccess : theme::kTextDim;
                playback::ui::paintStatusDot(
                    drawList,
                    {cx + dotSize * 0.5f, centreY},
                    dotSize * 0.5f,
                    rgbaFromImU32(dotCol),
                    autoPrevOn
                );
                cx += dotSize;
                if (showAutoText) {
                    cx += 7.0f * dp;
                    drawList->AddText(
                        {cx, widgets::textYForCentre(centreY, autoPrevText.c_str())},
                        autoPrevOn ? theme::kSuccess : theme::kTextDim,
                        autoPrevText.c_str()
                    );
                    cx += autoTextW;
                }
            }

            drawChevronGlyph(
                drawList,
                {capMax.x - centerPadX - chevronW * 0.35f, centreY},
                chevronW * 1.1f,
                centerOpen,
                theme::kTextDim,
                dp
            );

            if (widgets::beginAnchoredPopup("##compact-center-popover")) {
                float const itemH       = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.82f);
                float const activeRatio = ctx.commands.videoAspectRatio();
                ImGui::TextDisabled("%s", "playback.refactorEditor.viewport.aspectTooltip"_tr().c_str());
                for (auto const& preset : widgets::kAspectPresets) {
                    bool const selected = std::abs(activeRatio - preset.ratio) < 0.01f;
                    if (ImGui::Selectable(preset.label, selected, 0, {180.0f * dp, itemH})) {
                        ctx.commands.setVideoAspectRatio(preset.ratio);
                    }
                }
                ImGui::Separator();
                ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
                bool autoPrev = ctx.commands.isAutoPreviewEnabled();
                if (ImGui::MenuItem("playback.refactorEditor.viewport.autoPreview"_tr().c_str(), nullptr, &autoPrev)) {
                    ctx.commands.setAutoPreviewEnabled(autoPrev);
                }
                bool infoOverlay = ctx.commands.isInfoOverlayVisible();
                if (ImGui::MenuItem(
                        "playback.refactorEditor.viewport.infoOverlay"_tr().c_str(),
                        nullptr,
                        &infoOverlay
                    )) {
                    ctx.commands.setInfoOverlayVisible(infoOverlay);
                }
                bool camPath = ctx.commands.isCameraPathVisible();
                if (ImGui::MenuItem("playback.refactorEditor.menu.cameraPath"_tr().c_str(), nullptr, &camPath)) {
                    ctx.commands.toggleCameraPath();
                }
                ImGui::Separator();
                ImGui::TextDisabled("%s", "playback.refactorEditor.compactShell.guides"_tr().c_str());
                guides::GuideSet const activeGuides = ctx.commands.compositionGuides();
                guides::GuideSet       updated      = activeGuides;
                ImGui::MenuItem("playback.refactorEditor.viewport.guideThirds"_tr().c_str(), nullptr, &updated.thirds);
                ImGui::MenuItem("playback.refactorEditor.viewport.guideCentre"_tr().c_str(), nullptr, &updated.centre);
                ImGui::MenuItem("playback.refactorEditor.viewport.guideSafe"_tr().c_str(), nullptr, &updated.safe);
                if (!(updated == activeGuides)) {
                    ctx.commands.setCompositionGuides(updated);
                }
                ImGui::PopItemFlag();

                auto const& compatReport = ctx.state.compatibilityReport;
                bool const  showCompat   = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade
                                     || compatReport.mode == core::format::ReplayCompatibilityMode::Downgrade;
                if (showCompat) {
                    ImGui::Separator();
                    bool const        isUpgrade = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade;
                    std::string const compatVer =
                        ctx.state.recordedGameVersion.empty() ? "?" : ctx.state.recordedGameVersion;
                    ImGui::TextUnformatted("playback.refactorEditor.compat.tooltipHeader"_tr(compatVer).c_str());
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(isUpgrade ? theme::kAccent : theme::kWarning),
                        "%s",
                        (isUpgrade ? "playback.refactorEditor.compat.tooltipUpgrade"_tr()
                                   : "playback.refactorEditor.compat.tooltipDowngrade"_tr())
                            .c_str()
                    );
                }
                widgets::endAnchoredPopup();
            }
        }

        // Safely drive EditorMenuBar modals/dialogs without rendering a desktop menu strip.
        editor.mMenuBar.draw(ctx);
        ImGui::End();
    }

    float const workTop    = topChromeBottom;
    float const dockMargin = std::round(8.0f * dp);
    float const dockBottom = safeRect.bottom() - dockMargin;

    // Precompute floating SideSheet geometry so the SideSheet and its paired slim transport bar share exact margins.
    bool const  showSideSheet = drawerOpen && !solution.inspectorRect.empty();
    float const sheetInset    = dockMargin;
    float const sheetTop      = std::max(solution.inspectorRect.y + sheetInset, topChromeBottom + sheetInset);
    float const sheetRight    = safeRect.right() - sheetInset;
    float const sheetBottom   = dockBottom;
    float const maxSheetW     = std::max(1.0f, safeRect.w - sheetInset * 2.0f);
    float const sheetW =
        std::min(maxSheetW, std::round(std::min(solution.inspectorRect.w, std::max(220.0f * dp, safeRect.w * 0.44f))));
    float const sheetLeft = sheetRight - sheetW;
    float const sheetH    = std::max(1.0f, sheetBottom - sheetTop);

    // Precompute bottom Jog Wheel geometry when open so Bottom Dock & Camera Rig respect its bounds with zero overlap.
    bool const  showJogWheel = mJogWheelOpen && !mMultiTrackOpen && !drawerOpen;
    float const jogMarginR   = std::round(10.0f * dp);
    float const jogMarginB   = dockMargin;
    float const jogRadius =
        std::clamp(78.0f * dp, 54.0f * dp, std::min((safeRect.bottom() - workTop) * 0.30f, safeRect.w * 0.14f));
    ImVec2 const jogCenter{safeRect.right() - jogMarginR - jogRadius, safeRect.bottom() - jogMarginB - jogRadius};

    std::string const jogPlayheadLabel = "playback.refactorEditor.compactShell.jogPlayhead"_tr();
    std::string const jogNudgeLabel    = "playback.refactorEditor.compactShell.jogNudge"_tr();
    float const       jogModeBtnH  = std::clamp(std::round(32.0f * dp), std::round(28.0f * dp), std::round(38.0f * dp));
    float const       jogModeW1    = measureGlassButtonWidth(jogPlayheadLabel.c_str(), 48.0f * dp, false, dp);
    float const       jogModeW2    = measureGlassButtonWidth(jogNudgeLabel.c_str(), 48.0f * dp, false, dp);
    float const       jogModePillW = jogModeW1 + jogModeW2 + 10.0f * dp;
    float const       jogModeGap   = std::round(8.0f * dp);
    float const       jogAreaLeft  = jogCenter.x - jogRadius - jogModeGap - jogModePillW;
    float const       jogAreaTop   = jogCenter.y - jogRadius - 28.0f * dp;

    // Precompute bottom dock top Y for Camera Rig placement.
    float const scrubDockH     = std::clamp(std::round(64.0f * dp), std::round(56.0f * dp), std::round(72.0f * dp));
    float const contextStripH  = std::clamp(std::round(38.0f * dp), std::round(34.0f * dp), std::round(42.0f * dp));
    float const stripDockGap   = std::round(8.0f * dp);
    float const scrubDockTop   = dockBottom - scrubDockH;
    float const rigBottomLimit = scrubDockTop - stripDockGap - contextStripH - std::round(10.0f * dp);

    // 6. Layer 3: Live Thumb-Zone 3D Camera Rig (hidden automatically on keyboard/mouse or gamepad).
    if (solution.showVirtualCameraRig && !exportActive) {
        if (!ctx.state.followingRecordedPlayer && ctx.commands.isTouchVirtualJoystickEnabled()) {
            float const speed = kBaseFlySpeed * flySpeedMultiplier(mFlySpeedTier);
            float const dt    = std::clamp(io.DeltaTime, 0.0f, 0.1f);

            // 6a. Lower-Left Virtual Thumbstick
            {
                float const availH   = std::max(80.0f * dp, rigBottomLimit - workTop);
                float const stickR   = std::clamp(50.0f * dp, 34.0f * dp, availH * 0.44f);
                float const diameter = stickR * 2.0f;
                float const stickX   = safeRect.x + 14.0f * dp;
                float const idealY   = workTop + (rigBottomLimit - workTop - diameter) * 0.64f;
                float const stickY =
                    std::clamp(idealY, workTop + 8.0f * dp, std::max(workTop + 8.0f * dp, rigBottomLimit - diameter));

                ImGui::SetNextWindowPos({stickX, stickY});
                ImGui::SetNextWindowSize({diameter, diameter});
                ImGui::Begin("##CompactVirtualJoystick", nullptr, overlayFlags | inputBlock);

                ImVec2 const winOrigin = ImGui::GetWindowPos();
                ImVec2 const center{winOrigin.x + stickR, winOrigin.y + stickR};
                ImGui::SetCursorPos({0.0f, 0.0f});
                ImGui::InvisibleButton("##compact-move-stick", {diameter, diameter});
                bool const active  = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
                bool const hovered = ImGui::IsItemHovered();

                core::ui::JoystickOutput joyOut{};
                float const              maxThumbR = stickR * 0.62f;
                if (active) {
                    float const dx = io.MousePos.x - center.x;
                    float const dy = io.MousePos.y - center.y;
                    joyOut         = core::ui::evaluateVirtualJoystick(dx, dy, maxThumbR);
                    if (joyOut.magnitude > 0.0f && dt > 0.0f) {
                        ctx.commands
                            .adjustFreeCamera(joyOut.forward * speed * dt, joyOut.right * speed * dt, 0.0f, 0.0f, 0.0f);
                    }
                }

                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddCircleFilled(center, stickR, kGlassRigBg, 40);
                dl->PathClear();
                dl->PathArcTo(center, std::max(1.0f, stickR - 1.0f), -kPi * 0.78f, -kPi * 0.22f, 18);
                dl->PathStroke(kGlassTopSheen, ImDrawFlags_None, 1.0f);
                dl->AddCircle(
                    center,
                    stickR,
                    active    ? theme::withAlpha(theme::kAccent, 0xe0)
                    : hovered ? kGlassBorderHi
                              : kGlassBorder,
                    40,
                    active ? 1.5f : 1.0f
                );
                dl->AddCircle(center, stickR * 0.56f, IM_COL32(0xff, 0xff, 0xff, 0x20), 32, 1.0f);

                // 4 subtle cardinal ticks.
                float const tickInner = stickR * 0.78f;
                float const tickOuter = stickR * 0.90f;
                for (int i = 0; i < 4; ++i) {
                    float const a = static_cast<float>(i) * (kPi * 0.5f);
                    dl->AddLine(
                        {center.x + std::cos(a) * tickInner, center.y + std::sin(a) * tickInner},
                        {center.x + std::cos(a) * tickOuter, center.y + std::sin(a) * tickOuter},
                        IM_COL32(0xff, 0xff, 0xff, 0x48),
                        1.4f
                    );
                }

                if (!active) {
                    std::string const stickLabel = "playback.refactorEditor.compactShell.moveStick"_tr();
                    ImVec2 const      labelSize  = ImGui::CalcTextSize(stickLabel.c_str());
                    dl->AddText(
                        {center.x - labelSize.x * 0.5f, winOrigin.y + diameter - labelSize.y - 6.0f * dp},
                        IM_COL32(0xe6, 0xec, 0xf5, 0xc8),
                        stickLabel.c_str()
                    );
                }

                // Glowing blue inner thumb knob.
                ImVec2 const knobPos{center.x + joyOut.thumbOffsetX, center.y + joyOut.thumbOffsetY};
                float const  knobR = stickR * 0.34f;
                dl->AddCircleFilled(
                    knobPos,
                    knobR + (active ? 6.0f : 3.5f) * dp,
                    theme::withAlpha(theme::kAccent, active ? 0x58 : 0x30),
                    28
                );
                dl->AddCircleFilled(knobPos, knobR, active ? theme::kButtonPrimaryHover : theme::kAccent, 28);
                dl->AddCircle(knobPos, knobR, IM_COL32(0xff, 0xff, 0xff, active ? 0xee : 0xa8), 28, 1.4f);

                ImGui::End();
            }

            // 6b. Right Thumb-Edge Vertical Stack: [Up] [Down] [0.5x / 1.0x / 2.0x]
            {
                float const btnD       = std::clamp(44.0f * dp, 38.0f * dp, 48.0f * dp);
                float const stackGap   = 8.0f * dp;
                float const stackH     = btnD * 3.0f + stackGap * 2.0f;
                float const rightLimit = showJogWheel ? (jogAreaTop - 8.0f * dp) : rigBottomLimit;

                if (rightLimit - workTop >= stackH + 8.0f * dp) {
                    float const stackX = safeRect.right() - 14.0f * dp - btnD;
                    float const idealY = workTop + (rightLimit - workTop - stackH) * 0.65f;
                    float const stackY =
                        std::clamp(idealY, workTop + 6.0f * dp, std::max(workTop + 6.0f * dp, rightLimit - stackH));

                    ImGui::SetNextWindowPos({stackX, stackY});
                    ImGui::SetNextWindowSize({btnD, stackH});
                    ImGui::Begin("##CompactAltitudeStack", nullptr, overlayFlags | inputBlock);
                    ImDrawList* dl = ImGui::GetWindowDrawList();

                    auto drawCircleRigButton = [&](char const* id, float localY, bool accent, auto&& drawContent) {
                        ImGui::SetCursorPos({0.0f, localY});
                        ImVec2 const pos = ImGui::GetCursorScreenPos();
                        auto const   res = playback::ui::interact(
                            id,
                            core::ui::RectF{pos.x, pos.y, btnD, btnD},
                            playback::ui::InteractionOptions{.advanceCursor = true}
                        );
                        bool const   clicked = res.clicked;
                        bool const   hovered = res.hovered;
                        bool const   held    = res.held;
                        ImVec2 const centre{pos.x + btnD * 0.5f, pos.y + btnD * 0.5f};
                        float const  r = btnD * 0.5f;

                        ImU32 const fill = held    ? theme::withAlpha(theme::kAccent, 0x62)
                                         : accent  ? theme::withAlpha(theme::kAccent, 0x38)
                                         : hovered ? IM_COL32(22, 27, 37, 230)
                                                   : kGlassBg;
                        ImU32 const rim  = (held || accent) ? theme::withAlpha(theme::kAccent, 0xd8)
                                         : hovered          ? kGlassBorderHi
                                                            : kGlassBorder;
                        dl->AddCircleFilled(centre, r, fill, 28);
                        dl->PathClear();
                        dl->PathArcTo(centre, std::max(1.0f, r - 1.0f), -kPi * 0.78f, -kPi * 0.22f, 14);
                        dl->PathStroke(kGlassTopSheen, ImDrawFlags_None, 1.0f);
                        dl->AddCircle(centre, r, rim, 28, (held || accent) ? 1.25f : 1.0f);
                        drawContent(centre, held || hovered || accent);
                        return std::pair<bool, bool>{clicked, held};
                    };

                    // [Up] Ascend
                    auto const [ascClicked, ascHeld] =
                        drawCircleRigButton("##rig-ascend", 0.0f, false, [&](ImVec2 centre, bool lit) {
                            drawArrowGlyph(
                                dl,
                                centre,
                                btnD * 0.58f,
                                true,
                                lit ? theme::kIconHighlight : theme::kIconActive,
                                dp
                            );
                        });
                    (void)ascClicked;
                    if (ascHeld && dt > 0.0f) {
                        ctx.commands.adjustFreeCamera(0.0f, 0.0f, speed * dt, 0.0f, 0.0f);
                    }

                    // [Down] Descend
                    auto const [descClicked, descHeld] =
                        drawCircleRigButton("##rig-descend", btnD + stackGap, false, [&](ImVec2 centre, bool lit) {
                            drawArrowGlyph(
                                dl,
                                centre,
                                btnD * 0.58f,
                                false,
                                lit ? theme::kIconHighlight : theme::kIconActive,
                                dp
                            );
                        });
                    (void)descClicked;
                    if (descHeld && dt > 0.0f) {
                        ctx.commands.adjustFreeCamera(0.0f, 0.0f, -speed * dt, 0.0f, 0.0f);
                    }

                    // [0.5x / 1.0x / 2.0x] Fly speed tier cycle
                    std::string const tierLabel        = formatFlySpeedTag(mFlySpeedTier);
                    auto const [tierClicked, tierHeld] = drawCircleRigButton(
                        "##rig-fly-speed",
                        (btnD + stackGap) * 2.0f,
                        mFlySpeedTier != 1,
                        [&](ImVec2 centre, bool lit) {
                            ImVec2 const ts = ImGui::CalcTextSize(tierLabel.c_str());
                            dl->AddText(
                                {centre.x - ts.x * 0.5f, widgets::textYForCentre(centre.y, tierLabel.c_str())},
                                lit ? theme::kIconHighlight : theme::kText,
                                tierLabel.c_str()
                            );
                        }
                    );
                    (void)tierHeld;
                    if (tierClicked) {
                        mFlySpeedTier = (mFlySpeedTier + 1) % 3;
                    }

                    ImGui::End();
                }
            }
        } else if (ctx.state.followingRecordedPlayer && ctx.state.followThirdPerson) {
            // Single clean frosted [Reset Orbit] pill at the right thumb edge during 3P follow.
            std::string const resetLabel = "playback.refactorEditor.compactShell.resetOrbit"_tr();
            float const       pillH      = std::clamp(40.0f * dp, 36.0f * dp, 44.0f * dp);
            float const       pillW      = measureGlassButtonWidth(resetLabel.c_str(), minHit, true, dp);
            float const       rightLimit = showJogWheel ? (jogAreaTop - 10.0f * dp) : rigBottomLimit;
            float const       pillX      = std::max(safeRect.x + 12.0f * dp, safeRect.right() - 14.0f * dp - pillW);
            float const       pillY      = std::max(workTop + 8.0f * dp, rightLimit - pillH);

            ImGui::SetNextWindowPos({pillX, pillY});
            ImGui::SetNextWindowSize({pillW, pillH});
            ImGui::Begin("##CompactResetOrbitPill", nullptr, overlayFlags | inputBlock);
            ImGui::SetCursorPos({0.0f, 0.0f});
            if (glassButton(
                    "##rig-reset-orbit",
                    resetLabel.c_str(),
                    {pillW, pillH},
                    {.pillShape = true},
                    dp,
                    ICON_RESET,
                    resetLabel.c_str(),
                    allowTooltips
                )) {
                ctx.commands.resetThirdPersonOrbit();
            }
            ImGui::End();
        }
    }

    // 7. Layer 4: Bottom Thumb-Zone Precision Timeline Dock (!mMultiTrackOpen && !mFocusCleanMode).
    if (!mMultiTrackOpen) {
        if (showSideSheet) {
            // Board 06 State A: Slim transport + progress pill aligned to the floating SideSheet baseline.
            float const dockLeft  = safeRect.x + dockMargin;
            float const dockRight = sheetLeft - sheetInset;
            float const dockW     = dockRight - dockLeft;
            float const slimH     = std::clamp(std::round(48.0f * dp), std::round(42.0f * dp), std::round(52.0f * dp));
            float const slimY     = sheetBottom - slimH;

            if (dockW >= 140.0f * dp) {
                ImGui::SetNextWindowPos({dockLeft, slimY});
                ImGui::SetNextWindowSize({dockW, slimH});
                ImGui::Begin("##CompactSideSheetDock", nullptr, overlayFlags | inputBlock);
                ImVec2 const winOrigin = ImGui::GetWindowPos();
                ImDrawList*  dl        = ImGui::GetWindowDrawList();
                drawFrostedPill(
                    dl,
                    winOrigin,
                    {winOrigin.x + dockW, winOrigin.y + slimH},
                    std::round(14.0f * dp),
                    kGlassBg,
                    kGlassBorder
                );

                float const padX  = 8.0f * dp;
                float const gap   = 4.0f * dp;
                float const playD = std::clamp(36.0f * dp, 30.0f * dp, slimH - 8.0f * dp);
                float const stepD = std::max(28.0f * dp, playD - 4.0f * dp);
                float const playY = (slimH - playD) * 0.5f;
                float const stepY = (slimH - stepD) * 0.5f;

                ImGui::SetCursorPos({padX, stepY});
                if (circularTransportButton(
                        "##slim-prev",
                        widgets::VectorIcon::StepBack,
                        stepD,
                        canStepBack,
                        false,
                        dp
                    )) {
                    ctx.commands.seekRelative(-1);
                }
                ImGui::SetCursorPos({padX + stepD + gap, playY});
                if (circularTransportButton(
                        "##slim-play",
                        ctx.state.paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause,
                        playD,
                        total > 0,
                        true,
                        dp
                    )) {
                    ctx.submitAction({playback::state::EditorActionType::TogglePause});
                }
                ImGui::SetCursorPos({padX + stepD + gap + playD + gap, stepY});
                if (circularTransportButton(
                        "##slim-next",
                        widgets::VectorIcon::StepForward,
                        stepD,
                        canStepForward,
                        false,
                        dp
                    )) {
                    ctx.commands.seekRelative(1);
                }

                std::string const tcStr   = widgets::formatTick(currentTick) + " / " + widgets::formatTick(total);
                float const       tcW     = ImGui::CalcTextSize(tcStr.c_str()).x;
                bool const        showTc  = dockW >= 270.0f * dp;
                float const       trackX0 = padX + stepD * 2.0f + playD + gap * 3.0f + 8.0f * dp;
                float const       trackX1 = dockW - padX - (showTc ? (tcW + 10.0f * dp) : 4.0f * dp);
                float const       trackW  = trackX1 - trackX0;

                if (trackW >= 40.0f * dp) {
                    ImGui::SetCursorPos({trackX0, 0.0f});
                    ImGui::InvisibleButton("##slim-scrubber", {trackW, slimH});
                    bool const scrubActive = ImGui::IsItemActive();
                    if (total > 0 && (scrubActive || ImGui::IsItemClicked())) {
                        mScrubbingMiniBar = scrubActive;
                        float const t     = std::clamp((io.MousePos.x - (winOrigin.x + trackX0)) / trackW, 0.0f, 1.0f);
                        int const   targetTick = static_cast<int>(std::lround(t * static_cast<float>(total)));
                        if (targetTick != currentTick) ctx.commands.seekTo(targetTick);
                    } else if (!scrubActive) {
                        mScrubbingMiniBar = false;
                    }

                    float const railY = winOrigin.y + slimH * 0.5f;
                    float const railH = 4.0f * dp;
                    float const frac =
                        (total > 0)
                            ? std::clamp(static_cast<float>(currentTick) / static_cast<float>(total), 0.0f, 1.0f)
                            : 0.0f;
                    float const sx0   = winOrigin.x + trackX0;
                    float const sx1   = winOrigin.x + trackX1;
                    float const knobX = sx0 + trackW * frac;
                    dl->AddRectFilled(
                        {sx0, railY - railH * 0.5f},
                        {sx1, railY + railH * 0.5f},
                        IM_COL32(0xff, 0xff, 0xff, 0x26),
                        railH * 0.5f
                    );
                    if (knobX > sx0) {
                        dl->AddRectFilled(
                            {sx0, railY - railH * 0.5f},
                            {knobX, railY + railH * 0.5f},
                            theme::kAccent,
                            railH * 0.5f
                        );
                    }
                    dl->AddCircleFilled(
                        {knobX, railY},
                        (mScrubbingMiniBar ? 6.5f : 5.0f) * dp,
                        theme::kIconHighlight,
                        16
                    );
                    dl->AddCircle({knobX, railY}, (mScrubbingMiniBar ? 6.5f : 5.0f) * dp, theme::kAccent, 16, 1.5f);
                }

                if (showTc) {
                    dl->AddText(
                        {winOrigin.x + dockW - padX - tcW,
                         widgets::textYForCentre(winOrigin.y + slimH * 0.5f, tcStr.c_str())},
                        theme::kTextDim,
                        tcStr.c_str()
                    );
                }

                ImGui::End();
            }
        } else {
            // Board 05 & Board 06 State B: Row 1 Contextual Action Strip + Row 2 Fixed-Center-Playhead Scrub Dock.
            float const dockLeft  = safeRect.x + dockMargin;
            float const dockRight = showJogWheel ? std::max(dockLeft + 200.0f * dp, jogAreaLeft - dockMargin)
                                                 : (safeRect.right() - dockMargin);
            float const dockW     = std::max(160.0f * dp, dockRight - dockLeft);

            // Row 1: Floating Contextual Action Strip (8dp above scrub dock, driven by core::ui::contextStripCommands).
            {
                auto const stripMode = resolveContextStripMode(ctx.selection);
                auto const commands  = core::ui::contextStripCommands(stripMode);

                struct StripItem {
                    core::ui::EditorCommandId id;
                    std::string               label;
                    char const*               icon{nullptr};
                    bool                      enabled{true};
                    bool                      primaryBlue{false};
                    bool                      dangerTone{false};
                    bool                      active{false};
                };

                bool const hasSelectedClip = ctx.selection.getAs<state::editing::model::SelectedClip>() != nullptr;
                bool       clipExportOn    = false;
                if (hasSelectedClip && project) {
                    if (auto const* sc = ctx.selection.getAs<state::editing::model::SelectedClip>()) {
                        if (auto const* clip = state::editing::ClipOps::findClipById(*project, sc->clipId)) {
                            clipExportOn = clip->exportEnabled;
                        }
                    }
                }
                auto const activeEase = selectedInterpolationType(ctx);

                std::array<StripItem, core::ui::kContextStripCommandCount> items{};
                for (std::size_t i = 0; i < commands.size(); ++i) {
                    auto const cmd = commands[i];
                    StripItem  item{.id = cmd};
                    switch (cmd) {
                    case core::ui::EditorCommandId::AddKeyframe:
                        item.label       = "playback.refactorEditor.compactShell.keyframeShort"_tr();
                        item.icon        = ICON_ADD_KEYFRAME;
                        item.enabled     = project != nullptr && total > 0 && !exportActive;
                        item.primaryBlue = true;
                        break;
                    case core::ui::EditorCommandId::SplitClip:
                        item.label   = "playback.refactorEditor.compactShell.splitShort"_tr();
                        item.icon    = ICON_SPLIT;
                        item.enabled = ctx.commands.canSplitClipAtPlayhead() && !exportActive;
                        break;
                    case core::ui::EditorCommandId::AddMarker:
                        item.label   = "playback.refactorEditor.compactShell.addMarker"_tr();
                        item.icon    = ICON_ADD_MARKER;
                        item.enabled = project != nullptr && total > 0 && !exportActive;
                        break;
                    case core::ui::EditorCommandId::SpeedTool:
                        item.label = "playback.refactorEditor.compactShell.speedTool"_tr() + " "
                                   + formatSpeedTag(ctx.state.playbackSpeed);
                        item.icon    = ICON_TIMELAPSE;
                        item.enabled = total > 0;
                        item.active  = ImGui::IsPopupOpen("##compact-speed-popup");
                        break;
                    case core::ui::EditorCommandId::MoreMenu:
                        item.label  = "playback.refactorEditor.compactShell.more"_tr();
                        item.icon   = ICON_MORE;
                        item.active = ImGui::IsPopupOpen("##compact-more-menu");
                        break;
                    case core::ui::EditorCommandId::UpdatePose:
                        item.label       = "playback.refactorEditor.compactShell.updatePose"_tr();
                        item.icon        = ICON_REFRESH;
                        item.enabled     = project != nullptr && !exportActive;
                        item.primaryBlue = true;
                        break;
                    case core::ui::EditorCommandId::CycleEasing:
                        item.label   = activeEase ? ("playback.refactorEditor.compactShell.easing"_tr() + ": "
                                                   + interpolationLabel(*activeEase))
                                                  : "playback.refactorEditor.compactShell.easing"_tr();
                        item.icon    = ICON_TRANSITION;
                        item.enabled = project != nullptr && !exportActive;
                        item.active  = ImGui::IsPopupOpen("##compact-easing-popup");
                        break;
                    case core::ui::EditorCommandId::LookAtTarget:
                        item.label   = "playback.refactorEditor.compactShell.lookAt"_tr();
                        item.icon    = ICON_EYE;
                        item.enabled = project != nullptr;
                        break;
                    case core::ui::EditorCommandId::Duplicate:
                        item.label   = "playback.refactorEditor.compactShell.duplicate"_tr();
                        item.icon    = ICON_COPY;
                        item.enabled = ctx.selection.hasSelection() && !exportActive;
                        break;
                    case core::ui::EditorCommandId::Delete:
                        item.label      = "playback.refactorEditor.compactShell.deleteSelection"_tr();
                        item.icon       = ICON_TRASH;
                        item.enabled    = ctx.selection.hasSelection() && !exportActive;
                        item.dangerTone = true;
                        break;
                    case core::ui::EditorCommandId::TrimIn:
                        item.label   = "playback.refactorEditor.compactShell.trimIn"_tr();
                        item.icon    = ICON_CHEVRONS_RIGHT;
                        item.enabled = ctx.commands.canTrimClipAtPlayhead(true) && !exportActive;
                        break;
                    case core::ui::EditorCommandId::TrimOut:
                        item.label   = "playback.refactorEditor.compactShell.trimOut"_tr();
                        item.icon    = ICON_CHEVRONS_LEFT;
                        item.enabled = ctx.commands.canTrimClipAtPlayhead(false) && !exportActive;
                        break;
                    case core::ui::EditorCommandId::ToggleExport:
                        item.label   = "playback.refactorEditor.compactShell.clipExport"_tr();
                        item.icon    = ICON_CHECK;
                        item.enabled = hasSelectedClip && !exportActive;
                        item.active  = clipExportOn;
                        break;
                    }
                    items[i] = std::move(item);
                }

                float const stripPadX     = std::round(5.0f * dp);
                float const stripTailPadX = !items.back().primaryBlue ? std::round(6.0f * dp) : 0.0f;
                float const stripPadY     = std::round(3.0f * dp);
                float const itemGap       = std::round(4.0f * dp);
                float const btnH          = std::max(std::round(30.0f * dp), contextStripH - stripPadY * 2.0f);
                float const stripBtnY     = std::round((contextStripH - btnH) * 0.5f);
                float const minItemW      = std::max(btnH, std::round(36.0f * dp));

                std::array<float, core::ui::kContextStripCommandCount> itemWidths{};
                float fullStripW = stripPadX * 2.0f + stripTailPadX + itemGap * static_cast<float>(items.size() - 1);
                for (std::size_t i = 0; i < items.size(); ++i) {
                    itemWidths[i] =
                        measureGlassButtonWidth(items[i].label.c_str(), minItemW, items[i].icon != nullptr, dp);
                    fullStripW += itemWidths[i];
                }

                bool const iconOnlyStrip = fullStripW > dockW;
                float      stripW        = fullStripW;
                if (iconOnlyStrip) {
                    stripW = stripPadX * 2.0f + itemGap * static_cast<float>(items.size() - 1);
                    for (std::size_t i = 0; i < items.size(); ++i) {
                        itemWidths[i]  = minItemW;
                        stripW        += minItemW;
                    }
                }
                stripW = std::min(stripW, dockW);

                float const stripX = dockLeft + (dockW - stripW) * 0.5f;
                float const stripY = scrubDockTop - stripDockGap - contextStripH;

                ImGui::SetNextWindowPos({stripX, stripY});
                ImGui::SetNextWindowSize({stripW, contextStripH});
                ImGui::Begin("##CompactContextStrip", nullptr, overlayFlags | inputBlock);
                ImVec2 const winOrigin     = ImGui::GetWindowPos();
                float const  stripRounding = core::ui::concentricOuterRadius(btnH * 0.5f, stripPadY);
                float const  stripBtnR     = core::ui::concentricInnerRadius(stripRounding, stripBtnY);
                drawFrostedPill(
                    ImGui::GetWindowDrawList(),
                    winOrigin,
                    {winOrigin.x + stripW, winOrigin.y + contextStripH},
                    stripRounding,
                    kGlassBg,
                    kGlassBorder
                );

                ImGui::SetCursorPos({stripPadX, stripBtnY});
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (i > 0) ImGui::SameLine(0.0f, itemGap);
                    auto const&       item  = items[i];
                    std::string const btnId = "##ctx-cmd-" + std::to_string(i);
                    char const* const txt   = iconOnlyStrip ? "" : item.label.c_str();
                    if (glassButton(
                            btnId.c_str(),
                            txt,
                            {itemWidths[i], btnH},
                            {
                                .active         = item.active,
                                .enabled        = item.enabled,
                                .primaryBlue    = item.primaryBlue,
                                .dangerTone     = item.dangerTone,
                                .flat           = !item.primaryBlue && !item.active,
                                .pillShape      = true,
                                .customRounding = stripBtnR,
                            },
                            dp,
                            item.icon,
                            item.label.c_str(),
                            allowTooltips
                        )) {
                        switch (item.id) {
                        case core::ui::EditorCommandId::AddKeyframe:
                            ctx.commands.addCameraKeyframeAtPlayhead();
                            break;
                        case core::ui::EditorCommandId::SplitClip:
                            ctx.commands.splitClipAtPlayhead();
                            break;
                        case core::ui::EditorCommandId::AddMarker:
                            ctx.commands.addMarkerAtPlayhead();
                            break;
                        case core::ui::EditorCommandId::SpeedTool:
                            widgets::openAnchoredPopup("##compact-speed-popup");
                            break;
                        case core::ui::EditorCommandId::MoreMenu:
                            widgets::openAnchoredPopup("##compact-more-menu");
                            break;
                        case core::ui::EditorCommandId::UpdatePose:
                            if (auto const* kf = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
                                playback::state::EditorAction action{
                                    playback::state::EditorActionType::CaptureKeyframeFromView
                                };
                                action.id   = kf->trackId;
                                action.tick = kf->tick;
                                ctx.submitAction(std::move(action));
                            } else {
                                ctx.commands.addCameraKeyframeAtPlayhead();
                            }
                            break;
                        case core::ui::EditorCommandId::CycleEasing:
                            widgets::openAnchoredPopup("##compact-easing-popup");
                            break;
                        case core::ui::EditorCommandId::LookAtTarget:
                            openInspectorPage(InspectorPage::Selection);
                            break;
                        case core::ui::EditorCommandId::Duplicate:
                            ctx.commands.copySelection();
                            break;
                        case core::ui::EditorCommandId::Delete:
                            ctx.commands.deleteSelection();
                            break;
                        case core::ui::EditorCommandId::TrimIn:
                            ctx.commands.trimClipAtPlayhead(true);
                            break;
                        case core::ui::EditorCommandId::TrimOut:
                            ctx.commands.trimClipAtPlayhead(false);
                            break;
                        case core::ui::EditorCommandId::ToggleExport:
                            ctx.commands.toggleSelectedClipExport();
                            break;
                        }
                    }

                    // Popups anchored to their respective strip pills.
                    if (item.id == core::ui::EditorCommandId::SpeedTool
                        && widgets::beginAnchoredPopup("##compact-speed-popup")) {
                        float const itemH = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.80f);
                        for (float const spd : core::replay::playbackSpeeds()) {
                            std::string const optLabel = formatSpeedTag(spd);
                            bool const        selected = std::abs(ctx.state.playbackSpeed - spd) < 0.0001f;
                            if (ImGui::Selectable(optLabel.c_str(), selected, 0, {110.0f * dp, itemH})) {
                                playback::state::EditorAction action{
                                    playback::state::EditorActionType::SetPlaybackSpeed
                                };
                                action.speed = spd;
                                ctx.submitAction(std::move(action));
                                ImGui::CloseCurrentPopup();
                            }
                        }
                        widgets::endAnchoredPopup();
                    }

                    if (item.id == core::ui::EditorCommandId::CycleEasing
                        && widgets::beginAnchoredPopup("##compact-easing-popup")) {
                        float const itemH = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.80f);
                        for (int idx = 0; idx < 8; ++idx) {
                            auto const        val = static_cast<state::editing::model::CameraInterpolationType>(idx);
                            bool const        selected = activeEase.has_value() && *activeEase == val;
                            std::string const name     = interpolationLabel(val);
                            if (ImGui::Selectable(name.c_str(), selected, 0, {150.0f * dp, itemH})) {
                                applyInterpolationToSelection(ctx, idx);
                                ImGui::CloseCurrentPopup();
                            }
                        }
                        widgets::endAnchoredPopup();
                    }

                    if (item.id == core::ui::EditorCommandId::MoreMenu
                        && widgets::beginAnchoredPopup("##compact-more-menu")) {
                        float const itemH = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.82f);
                        if (ImGui::Selectable(
                                "playback.refactorEditor.compactShell.settings"_tr().c_str(),
                                false,
                                0,
                                {190.0f * dp, itemH}
                            )) {
                            openInspectorPage(InspectorPage::Settings);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::Separator();
                        if (ImGui::MenuItem(
                                "playback.refactorEditor.menu.copy"_tr().c_str(),
                                nullptr,
                                false,
                                ctx.selection.hasSelection() && !exportActive
                            )) {
                            ctx.commands.copySelection();
                        }
                        if (ImGui::MenuItem(
                                "playback.refactorEditor.menu.paste"_tr().c_str(),
                                nullptr,
                                false,
                                project != nullptr && !exportActive
                            )) {
                            ctx.commands.pasteAtPlayhead();
                        }
                        ImGui::Separator();
                        if (ImGui::MenuItem(
                                "playback.refactorEditor.timeline.addScene"_tr().c_str(),
                                nullptr,
                                false,
                                project != nullptr && !exportActive
                            )) {
                            ctx.submitAction({playback::state::EditorActionType::AddScene});
                        }
                        bool const hasExportRange =
                            ctx.commands.exportStartTick() >= 0 || ctx.commands.exportEndTick() >= 0;
                        if (ImGui::MenuItem(
                                "playback.refactorEditor.compactShell.clearExportRange"_tr().c_str(),
                                nullptr,
                                false,
                                hasExportRange && !exportActive
                            )) {
                            ctx.commands.clearExportRange();
                        }
                        ImGui::Separator();
                        ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
                        bool snapOn = ctx.commands.isSnapEnabled();
                        if (ImGui::MenuItem(
                                "playback.refactorEditor.compactShell.snap"_tr().c_str(),
                                nullptr,
                                &snapOn
                            )) {
                            ctx.commands.setSnapEnabled(snapOn);
                        }
                        if (ctx.uiMetrics.isTouch()) {
                            bool showTouchJoystick = ctx.commands.isTouchVirtualJoystickEnabled();
                            if (ImGui::MenuItem(
                                    "playback.refactorEditor.inspector.touchVirtualJoystick"_tr().c_str(),
                                    nullptr,
                                    &showTouchJoystick
                                )) {
                                ctx.commands.setTouchVirtualJoystickEnabled(showTouchJoystick);
                            }
                        }
                        guides::GuideSet const activeGuides = ctx.commands.compositionGuides();
                        guides::GuideSet       updated      = activeGuides;
                        ImGui::MenuItem(
                            "playback.refactorEditor.viewport.guideThirds"_tr().c_str(),
                            nullptr,
                            &updated.thirds
                        );
                        ImGui::MenuItem(
                            "playback.refactorEditor.viewport.guideCentre"_tr().c_str(),
                            nullptr,
                            &updated.centre
                        );
                        ImGui::MenuItem(
                            "playback.refactorEditor.viewport.guideSafe"_tr().c_str(),
                            nullptr,
                            &updated.safe
                        );
                        if (!(updated == activeGuides)) {
                            ctx.commands.setCompositionGuides(updated);
                        }
                        ImGui::PopItemFlag();
                        widgets::endAnchoredPopup();
                    }
                }
                ImGui::End();
            }

            // Row 2: Fixed-Center-Playhead Precision Scrub Dock (~64dp).
            {
                ImGui::SetNextWindowPos({dockLeft, scrubDockTop});
                ImGui::SetNextWindowSize({dockW, scrubDockH});
                ImGui::Begin("##CompactScrubDock", nullptr, overlayFlags | inputBlock);
                ImVec2 const winOrigin  = ImGui::GetWindowPos();
                ImDrawList*  dl         = ImGui::GetWindowDrawList();
                float const  padX       = 8.0f * dp;
                float const  padY       = 6.0f * dp;
                float const  dockRadius = core::ui::concentricOuterRadius(std::round(8.0f * dp), padY);
                drawFrostedPill(
                    dl,
                    winOrigin,
                    {winOrigin.x + dockW, winOrigin.y + scrubDockH},
                    dockRadius,
                    kGlassBg,
                    kGlassBorder
                );

                float const flankGap  = 5.0f * dp;
                float const playD     = std::clamp(44.0f * dp, 38.0f * dp, scrubDockH - 10.0f * dp);
                float const stepD     = std::clamp(40.0f * dp, 34.0f * dp, scrubDockH - 12.0f * dp);
                float const flankBtnH = std::clamp(42.0f * dp, 36.0f * dp, scrubDockH - 12.0f * dp);
                float const playY     = (scrubDockH - playD) * 0.5f;
                float const stepY     = (scrubDockH - stepD) * 0.5f;
                float const flankBtnY = (scrubDockH - flankBtnH) * 0.5f;
                float const flankBtnR =
                    std::max(std::round(6.0f * dp), core::ui::concentricInnerRadius(dockRadius, flankBtnY));

                // When Jog Wheel is open, its hub already carries Play/Pause; omit duplicate Play/Pause on narrow
                // widths.
                bool const  showDockPlay = !showJogWheel || (dockW >= 420.0f * dp);
                float const leftFlankW =
                    showDockPlay ? (stepD * 2.0f + playD + flankGap * 2.0f) : (stepD * 2.0f + flankGap);

                std::string const multiLabel = "playback.refactorEditor.compactShell.multiTrack"_tr();
                std::string const jogLabel   = "playback.refactorEditor.compactShell.jogWheel"_tr();
                bool const        condenseR  = showJogWheel || (dockW < 540.0f * dp);
                float const       multiBtnW =
                    condenseR ? flankBtnH : measureGlassButtonWidth(multiLabel.c_str(), flankBtnH, true, dp);
                float const jogBtnW =
                    condenseR ? flankBtnH : measureGlassButtonWidth(jogLabel.c_str(), flankBtnH, true, dp);
                float const rightFlankW = showJogWheel ? multiBtnW : (multiBtnW + jogBtnW + flankGap);

                // Left flank: [<] [Play/Pause] [>]
                float curX = padX;
                ImGui::SetCursorPos({curX, stepY});
                if (circularTransportButton(
                        "##dock-step-back",
                        widgets::VectorIcon::StepBack,
                        stepD,
                        canStepBack,
                        false,
                        dp,
                        "playback.refactorEditor.timeline.previousTick"_tr().c_str(),
                        allowTooltips
                    )) {
                    ctx.commands.seekRelative(-1);
                }
                curX += stepD + flankGap;

                if (showDockPlay) {
                    ImGui::SetCursorPos({curX, playY});
                    if (circularTransportButton(
                            "##dock-play-pause",
                            ctx.state.paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause,
                            playD,
                            total > 0,
                            true,
                            dp,
                            (ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                              : "playback.refactorEditor.timeline.pause"_tr())
                                .c_str(),
                            allowTooltips
                        )) {
                        ctx.submitAction({playback::state::EditorActionType::TogglePause});
                    }
                    curX += playD + flankGap;
                }

                ImGui::SetCursorPos({curX, stepY});
                if (circularTransportButton(
                        "##dock-step-fwd",
                        widgets::VectorIcon::StepForward,
                        stepD,
                        canStepForward,
                        false,
                        dp,
                        "playback.refactorEditor.timeline.nextTick"_tr().c_str(),
                        allowTooltips
                    )) {
                    ctx.commands.seekRelative(1);
                }

                // Right flank: [Multi-track] [Jog Wheel]
                float const rightFlankX = dockW - padX - rightFlankW;
                ImGui::SetCursorPos({rightFlankX, flankBtnY});
                if (glassButton(
                        "##dock-multitrack",
                        condenseR ? "" : multiLabel.c_str(),
                        {multiBtnW, flankBtnH},
                        {.active = mMultiTrackOpen, .flat = true, .pillShape = false, .customRounding = flankBtnR},
                        dp,
                        ICON_LIST,
                        multiLabel.c_str(),
                        allowTooltips
                    )) {
                    setMultiTrackOpen(!mMultiTrackOpen);
                }
                if (!showJogWheel) {
                    ImGui::SameLine(0.0f, flankGap);
                    if (glassButton(
                            "##dock-jogwheel",
                            condenseR ? "" : jogLabel.c_str(),
                            {jogBtnW, flankBtnH},
                            {.active         = mJogWheelOpen,
                             .accentOrange   = true,
                             .flat           = true,
                             .pillShape      = false,
                             .customRounding = flankBtnR},
                            dp,
                            nullptr,
                            jogLabel.c_str(),
                            allowTooltips,
                            true
                        )) {
                        setJogWheelOpen(!mJogWheelOpen);
                    }
                }

                // Center Wide Fixed-Center-Playhead Track Strip.
                float const stripLocalX0 = padX + leftFlankW + 10.0f * dp;
                float const stripLocalX1 = rightFlankX - 10.0f * dp;
                float const stripW       = stripLocalX1 - stripLocalX0;
                float const stripH       = scrubDockH - padY * 2.0f;

                if (stripW >= 60.0f * dp && stripH >= 24.0f * dp) {
                    ImVec2 const stripMin{winOrigin.x + stripLocalX0, winOrigin.y + padY};
                    ImVec2 const stripMax{stripMin.x + stripW, stripMin.y + stripH};
                    float const  stripCenterX = (stripMin.x + stripMax.x) * 0.5f;
                    float const  pxPerTick    = 6.0f * dp * mFixedStripZoom;

                    ImGui::SetCursorPos({stripLocalX0, padY});
                    ImGui::InvisibleButton("##compact-fixed-strip", {stripW, stripH});
                    bool const stripHovered = ImGui::IsItemHovered();
                    bool const stripActive  = ImGui::IsItemActive();

                    // Pinch-to-zoom inside strip.
                    core::ui::RectF const stripRect{stripMin.x, stripMin.y, stripW, stripH};
                    if (ctx.gesture.pinchActive
                        && stripRect.contains(ctx.gesture.pinchCenterX, ctx.gesture.pinchCenterY)
                        && std::isfinite(ctx.gesture.pinchScaleDelta) && ctx.gesture.pinchScaleDelta > 0.0f) {
                        mFixedStripZoom = std::clamp(
                            mFixedStripZoom * ctx.gesture.pinchScaleDelta,
                            kFixedStripMinZoom,
                            kFixedStripMaxZoom
                        );
                    } else if (stripHovered && io.MouseWheel != 0.0f) {
                        float const factor = (io.MouseWheel > 0.0f) ? 1.15f : (1.0f / 1.15f);
                        mFixedStripZoom = std::clamp(mFixedStripZoom * factor, kFixedStripMinZoom, kFixedStripMaxZoom);
                    }

                    // Drag track under fixed center playhead with magnetic keyframe snap.
                    if (ImGui::IsItemActivated() && total > 0 && !ctx.gesture.pinchActive) {
                        mScrubbingFixedStrip     = true;
                        mFixedStripDragStartX    = io.MousePos.x;
                        mFixedStripDragStartTick = currentTick;
                        mFixedStripSnapped       = false;
                    }

                    if (mScrubbingFixedStrip && stripActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)
                        && !ctx.gesture.pinchActive) {
                        float const dragDeltaX = io.MousePos.x - mFixedStripDragStartX;
                        int const   rawTarget  = mFixedStripDragStartTick
                                            - static_cast<int>(std::lround(dragDeltaX / std::max(0.5f, pxPerTick)));
                        int targetTick     = std::clamp(rawTarget, 0, total);
                        mFixedStripSnapped = false;
                        if (ctx.commands.isSnapEnabled()) {
                            if (auto const nearest = findNearestKeyframeTick(project.get(), targetTick)) {
                                float const distPx = std::abs(static_cast<float>(*nearest - targetTick)) * pxPerTick;
                                if (distPx <= 8.0f * dp) {
                                    targetTick         = *nearest;
                                    mFixedStripSnapped = true;
                                }
                            }
                        }
                        if (targetTick != currentTick) {
                            ctx.commands.seekTo(targetTick);
                        }
                    } else if (mScrubbingFixedStrip) {
                        // Tap near a diamond selects that camera keyframe so Context Strip switches immediately.
                        float const totalDrag = std::abs(io.MousePos.x - mFixedStripDragStartX);
                        if (totalDrag < 6.0f * dp && project) {
                            float       bestDist = 18.0f * dp;
                            std::string hitCamId;
                            int         hitTick = -1;
                            for (auto const& cam : project->cameras) {
                                if (!cam.enabled) continue;
                                for (auto const& [tick, kf] : cam.keysByTick) {
                                    (void)kf;
                                    float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                    float const d  = std::abs(io.MousePos.x - kx);
                                    if (d < bestDist) {
                                        bestDist = d;
                                        hitCamId = cam.id;
                                        hitTick  = tick;
                                    }
                                }
                            }
                            if (hitTick >= 0) {
                                ctx.selection.select(state::editing::model::SelectedKeyframe{hitCamId, hitTick});
                            }
                        }
                        mScrubbingFixedStrip = false;
                        mFixedStripSnapped   = false;
                    }

                    // Render recessed obsidian track well + clipped clips/keyframes/ruler.
                    drawFrostedPill(
                        dl,
                        stripMin,
                        stripMax,
                        core::ui::concentricInnerRadius(dockRadius, padY),
                        kTrackWellBg,
                        theme::kBorderSubtle,
                        false
                    );

                    float const rulerH    = 13.0f * dp;
                    float const overviewH = 3.0f * dp;
                    float const laneTop   = stripMin.y + rulerH + 2.0f * dp;
                    float const laneBot   = stripMax.y - overviewH - 5.0f * dp;
                    float const laneMidY  = (laneTop + laneBot) * 0.5f;

                    dl->PushClipRect(
                        {stripMin.x + 2.0f, stripMin.y + 1.0f},
                        {stripMax.x - 2.0f, stripMax.y - 1.0f},
                        true
                    );

                    // Out-of-bounds shading for tick < 0 and tick > total.
                    float const zeroX = stripCenterX + static_cast<float>(0 - currentTick) * pxPerTick;
                    float const endX  = stripCenterX + static_cast<float>(total - currentTick) * pxPerTick;
                    if (zeroX > stripMin.x) {
                        dl->AddRectFilled(
                            stripMin,
                            {std::min(zeroX, stripMax.x), stripMax.y},
                            IM_COL32(0x00, 0x00, 0x00, 0x58)
                        );
                    }
                    if (endX < stripMax.x) {
                        dl->AddRectFilled(
                            {std::max(endX, stripMin.x), stripMin.y},
                            stripMax,
                            IM_COL32(0x00, 0x00, 0x00, 0x58)
                        );
                    }

                    // Adaptive ruler ticks & labels.
                    std::string const badgeText = widgets::formatTick(currentTick);
                    float const       badgeFont = std::max(9.5f, metrics::font() * 0.74f);
                    ImVec2 const      badgeTSize =
                        ImGui::GetFont()->CalcTextSizeA(badgeFont, FLT_MAX, 0.0f, badgeText.c_str());
                    float const badgeW     = badgeTSize.x + 10.0f * dp;
                    float const badgeH     = badgeTSize.y + 4.0f * dp;
                    float const badgeHalfW = badgeW * 0.5f;
                    float const clearMinX  = stripCenterX - badgeHalfW - 8.0f * dp;
                    float const clearMaxX  = stripCenterX + badgeHalfW + 8.0f * dp;

                    int const majorStep  = (pxPerTick >= 9.0f * dp) ? 20 : (pxPerTick >= 3.2f * dp) ? 100 : 200;
                    int const minorStep  = std::max(5, majorStep / 5);
                    int const minVisTick = std::max(
                        0,
                        currentTick - static_cast<int>(std::ceil((stripW * 0.55f) / std::max(0.5f, pxPerTick)))
                    );
                    int const maxVisTick = std::min(
                        total,
                        currentTick + static_cast<int>(std::ceil((stripW * 0.55f) / std::max(0.5f, pxPerTick)))
                    );
                    int const   firstMinor = (minVisTick / minorStep) * minorStep;
                    float const smallFont  = std::max(9.0f, metrics::font() * 0.72f);

                    for (int t = firstMinor; t <= maxVisTick; t += minorStep) {
                        float const x     = stripCenterX + static_cast<float>(t - currentTick) * pxPerTick;
                        bool const  major = (t % majorStep) == 0;
                        dl->AddLine(
                            {x, stripMin.y + (major ? 2.0f : 7.0f) * dp},
                            {x, stripMin.y + rulerH},
                            major ? IM_COL32(0xff, 0xff, 0xff, 0x45) : IM_COL32(0xff, 0xff, 0xff, 0x1c),
                            1.0f
                        );
                        if (major) {
                            std::string const lbl = widgets::formatTickCompact(t);
                            ImVec2 const      labelSize =
                                ImGui::GetFont()->CalcTextSizeA(smallFont, FLT_MAX, 0.0f, lbl.c_str());
                            float const labelX             = x + 3.0f * dp;
                            bool const overlapsCenterBadge = (labelX + labelSize.x) >= clearMinX && labelX <= clearMaxX;
                            if (!overlapsCenterBadge) {
                                dl->AddText(
                                    ImGui::GetFont(),
                                    smallFont,
                                    {labelX, stripMin.y + 1.0f * dp},
                                    IM_COL32(0x9a, 0xa3, 0xb2, 0xc8),
                                    lbl.c_str()
                                );
                            }
                        }
                    }

                    // Camera clips relative to currentTick.
                    if (project) {
                        auto const* selectedClip = ctx.selection.getAs<state::editing::model::SelectedClip>();
                        for (auto const& cam : project->cameras) {
                            if (!cam.enabled) continue;
                            for (auto const& clip : cam.clips) {
                                float const x0 =
                                    stripCenterX + static_cast<float>(clip.inTick - currentTick) * pxPerTick;
                                float const x1 =
                                    stripCenterX + static_cast<float>(clip.outTick - currentTick) * pxPerTick;
                                if (x1 < stripMin.x || x0 > stripMax.x) continue;

                                bool const  isSel    = selectedClip && selectedClip->clipId == clip.id;
                                ImU32 const baseFill = clip.exportEnabled ? IM_COL32(0x17, 0x1c, 0x25, 0xe4)
                                                                          : IM_COL32(0x16, 0x1a, 0x22, 0xc0);
                                ImU32 const fill     = clip.exportEnabled
                                                         ? theme::withAlpha(theme::kAccent, isSel ? 0x62 : 0x44)
                                                         : IM_COL32(0x4b, 0x55, 0x63, 0x2e);
                                ImU32 const rim      = isSel              ? theme::kSelected
                                                     : clip.exportEnabled ? IM_COL32(255, 255, 255, 41)
                                                                          : IM_COL32(255, 255, 255, 26);
                                float const clipR    = 5.0f * dp;
                                dl->AddRectFilled({x0, laneTop}, {x1, laneBot}, baseFill, clipR);
                                dl->AddRectFilled({x0, laneTop}, {x1, laneBot}, fill, clipR);
                                if (clip.exportEnabled && (x1 - x0) > clipR + 4.0f) {
                                    dl->PushClipRect({x0 + 1.0f, laneTop}, {x1 - 1.0f, laneTop + 2.0f}, true);
                                    dl->AddLine(
                                        {x0 + clipR * 0.45f, laneTop + 1.0f},
                                        {x1 - clipR * 0.45f, laneTop + 1.0f},
                                        IM_COL32(255, 255, 255, 34),
                                        1.0f
                                    );
                                    dl->PopClipRect();
                                }
                                dl->AddRect({x0, laneTop}, {x1, laneBot}, rim, clipR, 0, isSel ? 1.5f : 1.0f);

                                float const visLeft  = std::max(x0, stripMin.x + 4.0f * dp);
                                float const visRight = std::min(x1, stripMax.x - 4.0f * dp);
                                if (!clip.name.empty() && (visRight - visLeft) >= 42.0f * dp) {
                                    std::string const label = elideText(clip.name, visRight - visLeft - 8.0f * dp);
                                    dl->AddText(
                                        ImGui::GetFont(),
                                        smallFont,
                                        {visLeft + 4.0f * dp, laneTop + 2.0f * dp},
                                        IM_COL32(0xcf, 0xe3, 0xff, 0xd8),
                                        label.c_str()
                                    );
                                }
                            }
                        }

                        // Markers along ruler line.
                        for (auto const& marker : project->markers) {
                            float const mx = stripCenterX + static_cast<float>(marker.tick - currentTick) * pxPerTick;
                            if (mx < stripMin.x || mx > stripMax.x) continue;
                            dl->AddLine(
                                {mx, stripMin.y + rulerH},
                                {mx, laneBot},
                                theme::withAlpha(theme::kSuccess, 0x88),
                                1.2f
                            );
                        }

                        // Diamond keyframes (camera + effect tracks) with subtle dark contrast halo.
                        float const dR          = std::clamp(5.2f * dp, 4.0f * dp, 6.5f * dp);
                        auto        drawDiamond = [&](float kx, bool selected, ImU32 baseFill) {
                            if (kx < stripMin.x - dR || kx > stripMax.x + dR) return;
                            float const  hR = dR + 2.0f * dp;
                            ImVec2 const haloPts[4]{
                                {kx,      laneMidY - hR},
                                {kx + hR, laneMidY     },
                                {kx,      laneMidY + hR},
                                {kx - hR, laneMidY     },
                            };
                            ImVec2 const pts[4]{
                                {kx,      laneMidY - dR},
                                {kx + dR, laneMidY     },
                                {kx,      laneMidY + dR},
                                {kx - dR, laneMidY     },
                            };
                            if (selected) {
                                dl->AddCircleFilled(
                                    {kx, laneMidY},
                                    dR + 3.5f * dp,
                                    theme::withAlpha(theme::kSelected, 0x45),
                                    16
                                );
                            }
                            dl->AddConvexPolyFilled(haloPts, 4, IM_COL32(10, 12, 16, 170));
                            dl->AddConvexPolyFilled(pts, 4, selected ? theme::kSelected : baseFill);
                            dl->AddPolyline(pts, 4, theme::kKeyframeOutline, ImDrawFlags_Closed, 1.2f);
                        };

                        for (auto const& cam : project->cameras) {
                            if (!cam.enabled) continue;
                            for (auto const& [tick, kf] : cam.keysByTick) {
                                (void)kf;
                                float const kx    = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                bool const  isSel = ctx.selection.isKeyframeSelected(cam.id, tick);
                                drawDiamond(kx, isSel, IM_COL32(0xf4, 0xf7, 0xff, 0xf0));
                            }
                        }
                        if (project->speedTrack.enabled) {
                            auto const sel = ctx.selection.selectedSpeedKeyframe();
                            for (auto const& [tick, kf] : project->speedTrack.keysByTick) {
                                (void)kf;
                                float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                drawDiamond(kx, sel && *sel == tick, theme::kSpeedFast);
                            }
                        }
                        if (project->freezeTrack.enabled) {
                            auto const sel = ctx.selection.selectedFreezeKeyframe();
                            for (auto const& [tick, kf] : project->freezeTrack.keysByTick) {
                                (void)kf;
                                float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                drawDiamond(kx, sel && *sel == tick, theme::kFreezeAccent);
                            }
                        }
                        if (project->timelapseTrack.enabled) {
                            auto const sel = ctx.selection.selectedTimelapseKeyframe();
                            for (auto const& [tick, kf] : project->timelapseTrack.keysByTick) {
                                (void)kf;
                                float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                drawDiamond(kx, sel && *sel == tick, theme::kTimelapseAccent);
                            }
                        }
                        if (project->timeOfDayTrack.enabled) {
                            for (auto const& [tick, kf] : project->timeOfDayTrack.keysByTick) {
                                (void)kf;
                                float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                drawDiamond(
                                    kx,
                                    ctx.selection.isTimeOfDayKeyframeSelected(tick),
                                    theme::kTimeOfDayAccent
                                );
                            }
                        }
                        if (project->weatherTrack.enabled) {
                            for (auto const& [tick, kf] : project->weatherTrack.keysByTick) {
                                (void)kf;
                                float const kx = stripCenterX + static_cast<float>(tick - currentTick) * pxPerTick;
                                drawDiamond(kx, ctx.selection.isWeatherKeyframeSelected(tick), theme::kSpeedSlow);
                            }
                        }
                    }

                    dl->PopClipRect();

                    // Mini Global Overview Bar along bottom edge of strip.
                    float const ovX0 = stripMin.x + 8.0f * dp;
                    float const ovX1 = stripMax.x - 8.0f * dp;
                    float const ovY  = stripMax.y - overviewH - 1.5f * dp;
                    float const ovFrac =
                        (total > 0)
                            ? std::clamp(static_cast<float>(currentTick) / static_cast<float>(total), 0.0f, 1.0f)
                            : 0.0f;
                    float const ovCurX = ovX0 + (ovX1 - ovX0) * ovFrac;
                    dl->AddRectFilled(
                        {ovX0, ovY},
                        {ovX1, ovY + overviewH},
                        IM_COL32(0xff, 0xff, 0xff, 0x1e),
                        overviewH * 0.5f
                    );
                    if (ovCurX > ovX0) {
                        dl->AddRectFilled({ovX0, ovY}, {ovCurX, ovY + overviewH}, theme::kAccent, overviewH * 0.5f);
                    }
                    dl->AddCircleFilled({ovCurX, ovY + overviewH * 0.5f}, overviewH * 0.9f, kOrangeAccent, 10);

                    // Fixed Center Playhead + Golden Magnetic Snap Halo + Rounded Orange Timecode Badge.
                    if (mFixedStripSnapped) {
                        dl->AddCircleFilled(
                            {stripCenterX, laneMidY},
                            14.0f * dp,
                            theme::withAlpha(theme::kSelected, 0x42),
                            24
                        );
                        dl->AddCircle(
                            {stripCenterX, laneMidY},
                            14.0f * dp,
                            theme::withAlpha(theme::kSelected, 0xd8),
                            24,
                            1.5f
                        );
                    }
                    dl->AddLine(
                        {stripCenterX, stripMin.y + 1.0f},
                        {stripCenterX, stripMax.y - 1.0f},
                        theme::withAlpha(kOrangeAccent, 0x38),
                        6.0f * dp
                    );
                    dl->AddLine(
                        {stripCenterX, stripMin.y + 1.0f},
                        {stripCenterX, stripMax.y - 1.0f},
                        kOrangeAccent,
                        std::max(1.8f, 2.0f * dp)
                    );

                    ImVec2 const badgeMin{stripCenterX - badgeHalfW, stripMin.y - 1.0f * dp};
                    ImVec2 const badgeMax{badgeMin.x + badgeW, badgeMin.y + badgeH};
                    dl->AddRectFilled(badgeMin, badgeMax, kOrangeAccent, badgeH * 0.5f);
                    dl->AddText(
                        ImGui::GetFont(),
                        badgeFont,
                        {badgeMin.x + 5.0f * dp, badgeMin.y + 2.0f * dp},
                        theme::kPlayheadLabel,
                        badgeText.c_str()
                    );
                }

                ImGui::End();
            }
        }
    }

    // 8. Layer 5: Expandable Translucent Edge Jog Wheel (Board 06 State B).
    if (showJogWheel) {
        float const winMinX = std::max(safeRect.x, jogAreaLeft - 4.0f * dp);
        float const winMinY = std::max(workTop, jogAreaTop - 4.0f * dp);
        float const winMaxX = std::min(safeRect.right(), jogCenter.x + jogRadius + 8.0f * dp);
        float const winMaxY = std::min(safeRect.bottom(), jogCenter.y + jogRadius + 8.0f * dp);
        float const winW    = std::max(1.0f, winMaxX - winMinX);
        float const winH    = std::max(1.0f, winMaxY - winMinY);

        ImGui::SetNextWindowPos({winMinX, winMinY});
        ImGui::SetNextWindowSize({winW, winH});
        ImGui::Begin("##CompactJogWheel", nullptr, overlayFlags | inputBlock);
        ImDrawList* dl = ImGui::GetWindowDrawList();

        float const hubD = std::clamp(44.0f * dp, 36.0f * dp, jogRadius * 0.92f);
        float const hubR = hubD * 0.5f;

        // 8a. Cohesive recessed obsidian pill trough [Timeline | Nudge] beside wheel + quiet borderless [x] close pill.
        float const modeBarH = jogModeBtnH + 6.0f * dp;
        float const modeBarX = jogAreaLeft - winMinX;
        float const modeBarY = std::clamp(
            (scrubDockTop + (scrubDockH - modeBarH) * 0.5f) - winMinY,
            4.0f * dp,
            std::max(4.0f * dp, winH - modeBarH - 4.0f * dp)
        );
        drawFrostedPill(
            dl,
            {winMinX + modeBarX, winMinY + modeBarY},
            {winMinX + modeBarX + jogModePillW, winMinY + modeBarY + modeBarH},
            core::ui::concentricOuterRadius(jogModeBtnH * 0.5f, 3.0f * dp),
            IM_COL32(0x0e, 0x11, 0x17, 0xe6),
            IM_COL32(255, 255, 255, 31),
            false
        );
        ImGui::SetCursorPos({modeBarX + 3.0f * dp, modeBarY + 3.0f * dp});
        if (glassButton(
                "##jog-mode-playhead",
                jogPlayheadLabel.c_str(),
                {jogModeW1, jogModeBtnH},
                {.active = !mJogNudgeMode, .flat = mJogNudgeMode, .pillShape = true},
                dp
            )) {
            mJogNudgeMode = false;
        }
        ImGui::SameLine(0.0f, 4.0f * dp);
        if (glassButton(
                "##jog-mode-nudge",
                jogNudgeLabel.c_str(),
                {jogModeW2, jogModeBtnH},
                {.active = mJogNudgeMode, .accentOrange = true, .flat = !mJogNudgeMode, .pillShape = true},
                dp
            )) {
            mJogNudgeMode = true;
        }

        // Quiet circular borderless [x] close pill with crisp 8dp clearance from both mode pill and jog dial rim.
        float const closeGap = std::round(8.0f * dp);
        float const closeD   = std::round(28.0f * dp);
        if (modeBarY >= closeD + closeGap) {
            float       closeX    = modeBarX + jogModePillW - closeD;
            float const closeY    = modeBarY - closeD - closeGap;
            float const localJogX = jogCenter.x - winMinX;
            float const localJogY = jogCenter.y - winMinY;
            float const dy        = (closeY + closeD * 0.5f) - localJogY;
            float const minDist   = jogRadius + closeD * 0.5f + closeGap;
            if (std::abs(dy) < minDist) {
                float const reqDx = std::sqrt(std::max(0.0f, minDist * minDist - dy * dy));
                closeX            = std::min(closeX, std::floor(localJogX - reqDx - closeD * 0.5f));
            }
            closeX = std::max(0.0f, closeX);
            ImGui::SetCursorPos({closeX, closeY});
            ImVec2 const          closeOrigin = ImGui::GetCursorScreenPos();
            core::ui::RectF const closeRect{closeOrigin.x, closeOrigin.y, closeD, closeD};
            auto const            closeRes = playback::ui::interact("##jog-close", closeRect, {.advanceCursor = true});
            bool const            closeClick = closeRes.clicked;
            bool const            closeHover = closeRes.hovered;
            bool const            closeHeld  = closeRes.held;
            ImVec2 const          closeCenter{closeOrigin.x + closeD * 0.5f, closeOrigin.y + closeD * 0.5f};
            dl->AddCircleFilled(closeCenter, closeD * 0.5f, IM_COL32(14, 17, 24, 148), 28);
            playback::ui::paintStateOverlay(
                dl,
                closeRect,
                closeRes.state,
                core::ui::Rgba8{255, 255, 255, 255},
                closeD * 0.5f
            );
            widgets::drawIconAtCentre(
                dl,
                ICON_CLOSE,
                closeCenter,
                (closeHover || closeHeld) ? theme::kIconHighlight : theme::kTextSecondary
            );
            if (allowTooltips) {
                widgets::itemTooltip("playback.refactorEditor.compactShell.close"_tr().c_str());
            }
            if (closeClick) {
                setJogWheelOpen(false);
            }
        }

        // 8b. Outer rotary ring submitted first with SetNextItemAllowOverlap so the center hub cleanly steals taps.
        ImVec2 const localCenter{jogCenter.x - winMinX, jogCenter.y - winMinY};
        ImGui::SetCursorPos({localCenter.x - jogRadius, localCenter.y - jogRadius});
        ImGui::SetNextItemAllowOverlap();
        ImGui::InvisibleButton("##jog-rotary-ring", {jogRadius * 2.0f, jogRadius * 2.0f});
        bool const ringActivated = ImGui::IsItemActivated();
        bool const ringHeld      = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);

        // 8c. Interactive center Play/Pause hub submitted on top of the outer ring.
        ImGui::SetCursorPos({localCenter.x - hubR, localCenter.y - hubR});
        bool const hubClicked = ImGui::InvisibleButton("##jog-center-hub", {hubD, hubD});
        bool const hubHovered = ImGui::IsItemHovered();
        bool const hubHeld    = ImGui::IsItemActive();
        if (hubClicked && total > 0) {
            ctx.submitAction({playback::state::EditorActionType::TogglePause});
        }

        bool const ringActive = ringHeld && !hubHeld;
        if (ringActivated && !hubHeld && !hubHovered) {
            float const dx   = io.MousePos.x - jogCenter.x;
            float const dy   = io.MousePos.y - jogCenter.y;
            float const dist = std::hypot(dx, dy);
            if (dist >= hubR * 0.9f && dist <= jogRadius + 10.0f * dp) {
                mDraggingJogWheel = true;
                mJogPrevAngle     = std::atan2(dy, dx);
                mJogAngleAccum    = 0.0f;
            }
        }

        if (mDraggingJogWheel && ringActive) {
            float const dx    = io.MousePos.x - jogCenter.x;
            float const dy    = io.MousePos.y - jogCenter.y;
            float const angle = std::atan2(dy, dx);
            float       delta = angle - mJogPrevAngle;
            if (delta > kPi) delta -= kTwoPi;
            if (delta < -kPi) delta += kTwoPi;
            mJogPrevAngle = angle;

            mJogVisualAngle     += delta;
            mJogAngleAccum      += delta;
            float const stepRad  = (mJogNudgeMode ? 14.0f : 10.0f) * kDegToRad;
            while (std::abs(mJogAngleAccum) >= stepRad) {
                int const step  = (mJogAngleAccum > 0.0f) ? 1 : -1;
                mJogAngleAccum -= static_cast<float>(step) * stepRad;
                if (mJogNudgeMode) {
                    nudgeSelectionOrPlayhead(ctx, step, total);
                } else {
                    ctx.commands.seekRelative(step);
                }
                mJogLastStepDelta   = step;
                mJogLastStepTimeSec = ImGui::GetTime();
            }
        } else {
            mDraggingJogWheel = false;
        }

        // 8d. Render precision physical cinema dial: drop-shadow rings, obsidian body, bevel track & 36 graduated
        // ticks.
        dl->AddCircleFilled({jogCenter.x, jogCenter.y + 2.0f * dp}, jogRadius + 5.5f * dp, IM_COL32(0, 0, 0, 36), 64);
        dl->AddCircleFilled({jogCenter.x, jogCenter.y + 1.2f * dp}, jogRadius + 3.0f * dp, IM_COL32(0, 0, 0, 64), 64);
        dl->AddCircleFilled({jogCenter.x, jogCenter.y + 0.5f * dp}, jogRadius + 1.2f * dp, IM_COL32(0, 0, 0, 97), 64);

        dl->AddCircleFilled(jogCenter, jogRadius, IM_COL32(14, 17, 24, 232), 64);

        // Subtle inner concentric bevel tracks and top rim sheen.
        dl->AddCircle(jogCenter, jogRadius - 13.5f * dp, IM_COL32(255, 255, 255, 18), 56, 1.0f);
        dl->AddCircle(jogCenter, jogRadius * 0.62f, IM_COL32(255, 255, 255, 18), 48, 1.0f);
        dl->PathClear();
        dl->PathArcTo(jogCenter, std::max(1.0f, jogRadius - 1.2f), -kPi * 0.78f, -kPi * 0.22f, 22);
        dl->PathStroke(IM_COL32(255, 255, 255, 28), ImDrawFlags_None, 1.0f);
        dl->AddCircle(
            jogCenter,
            jogRadius,
            (mDraggingJogWheel || mJogNudgeMode) ? theme::withAlpha(kOrangeAccent, mDraggingJogWheel ? 0xd8 : 0x90)
                                                 : IM_COL32(255, 255, 255, 34),
            64,
            (mDraggingJogWheel || mJogNudgeMode) ? 1.35f : 1.0f
        );

        // 36 graduated radial ticks around circumference (major every 3rd tick #94A0B6, minor #495264).
        constexpr int kTickCount = 36;
        for (int i = 0; i < kTickCount; ++i) {
            bool const  major = (i % 3) == 0;
            float const a     = mJogVisualAngle + (static_cast<float>(i) / static_cast<float>(kTickCount)) * kTwoPi;
            float const rOut  = jogRadius - (major ? 4.0f : 4.5f) * dp;
            float const rIn   = jogRadius - (major ? 12.0f : 8.5f) * dp;
            dl->AddLine(
                {jogCenter.x + std::cos(a) * rIn, jogCenter.y + std::sin(a) * rIn},
                {jogCenter.x + std::cos(a) * rOut, jogCenter.y + std::sin(a) * rOut},
                major ? IM_COL32(0x94, 0xa0, 0xb6, 0xeb) : IM_COL32(0x49, 0x52, 0x64, 0xdc),
                major ? 1.4f : 1.0f
            );
        }

        // Glowing orange active arc + luminous indicator pip on the dial rim.
        float const arcSpan = mDraggingJogWheel ? 0.95f : 0.55f;
        float const rimArcR = jogRadius - 2.0f * dp;
        dl->PathClear();
        dl->PathArcTo(jogCenter, rimArcR, mJogVisualAngle - arcSpan * 0.5f, mJogVisualAngle + arcSpan * 0.5f, 20);
        dl->PathStroke(
            theme::withAlpha(kOrangeAccent, mDraggingJogWheel ? 0x56 : 0x34),
            ImDrawFlags_None,
            std::max(4.5f, 5.5f * dp)
        );
        dl->PathClear();
        dl->PathArcTo(jogCenter, rimArcR, mJogVisualAngle - arcSpan * 0.5f, mJogVisualAngle + arcSpan * 0.5f, 20);
        dl->PathStroke(
            theme::withAlpha(kOrangeAccent, (mDraggingJogWheel || mJogNudgeMode) ? 0xf2 : 0xc0),
            ImDrawFlags_None,
            std::max(2.0f, 2.4f * dp)
        );
        float const  pipR = jogRadius - 2.5f * dp;
        ImVec2 const pipPos{
            jogCenter.x + std::cos(mJogVisualAngle) * pipR,
            jogCenter.y + std::sin(mJogVisualAngle) * pipR
        };
        dl->AddCircleFilled(pipPos, 6.2f * dp, theme::withAlpha(kOrangeAccent, 0x48), 16);
        dl->AddCircleFilled(pipPos, 3.2f * dp, kOrangeAccent, 16);
        dl->AddCircleFilled(pipPos, 1.4f * dp, IM_COL32(0xff, 0xf3, 0xe6, 0xee), 12);

        // Dark separation moat (#0E1117 @ 90%) around central 44dp primary blue [Play/Pause] hub.
        float const moatR = hubR + 5.0f * dp;
        dl->AddCircleFilled(jogCenter, moatR, IM_COL32(0x0e, 0x11, 0x17, 0xe6), 40);
        dl->AddCircle(jogCenter, moatR, IM_COL32(255, 255, 255, 22), 40, 1.0f);

        ImU32 const hubFill = (total <= 0) ? theme::withAlpha(theme::kAccent, 0x55)
                            : hubHeld      ? theme::kButtonPrimaryActive
                            : hubHovered   ? theme::kButtonPrimaryHover
                                           : theme::kAccent;
        if (total > 0) {
            int const hubHaloAlpha = hubHeld ? 0x58 : hubHovered ? 0x46 : 0x36;
            dl->AddCircleFilled(jogCenter, hubR + 3.0f * dp, theme::withAlpha(theme::kAccent, hubHaloAlpha), 36);
        }
        dl->AddCircleFilled(jogCenter, hubR, hubFill, 36);
        if (total > 0 && hubR > 4.0f) {
            dl->PathClear();
            dl->PathArcTo(jogCenter, std::max(1.0f, hubR - 1.0f), -kPi * 0.80f, -kPi * 0.20f, 16);
            dl->PathStroke(IM_COL32(255, 255, 255, 68), ImDrawFlags_None, 1.15f);
        }
        dl->AddCircle(jogCenter, hubR, theme::withAlpha(theme::kButtonPrimaryBorder, 0x90), 36, 1.0f);
        widgets::drawVectorIcon(
            dl,
            jogCenter,
            hubD * 0.90f,
            (total <= 0) ? IM_COL32(255, 255, 255, 112) : IM_COL32(255, 255, 255, 255),
            ctx.state.paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause
        );

        // 8e. Crisp translucent delta pill right above the wheel while rotating or briefly after stepping.
        double const sinceStep = ImGui::GetTime() - mJogLastStepTimeSec;
        if (mDraggingJogWheel || (sinceStep >= 0.0 && sinceStep <= 1.6)) {
            std::string const signedDelta =
                (mJogLastStepDelta > 0) ? ("+" + std::to_string(mJogLastStepDelta)) : std::to_string(mJogLastStepDelta);
            std::string const deltaStr =
                "playback.refactorEditor.compactShell.jogDelta"_tr(signedDelta, widgets::formatTick(currentTick));
            float const  fontSz = std::max(10.0f, metrics::font() * 0.80f);
            ImVec2 const tSize  = ImGui::GetFont()->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, deltaStr.c_str());
            float const  dpW    = tSize.x + 14.0f * dp;
            float const  dpH    = tSize.y + 8.0f * dp;
            float const  dpX    = std::clamp(jogCenter.x - dpW * 0.5f, winMinX + 2.0f, winMaxX - dpW - 2.0f);
            float const  dpY    = std::max(winMinY + 2.0f, jogCenter.y - jogRadius - dpH - 6.0f * dp);
            drawFrostedPill(
                dl,
                {dpX, dpY},
                {dpX + dpW, dpY + dpH},
                dpH * 0.5f,
                kGlassBg,
                theme::withAlpha(kOrangeAccent, 0xb8)
            );
            dl->AddText(ImGui::GetFont(), fontSz, {dpX + 7.0f * dp, dpY + 4.0f * dp}, kOrangeHover, deltaStr.c_str());
        }

        ImGui::End();
    }

    // 9. Layer 6: Non-Modal 38% Floating Right SideSheet (Board 06 State A) - aligned with bottom dock baseline.
    if (showSideSheet) {
        editor.mShellOverlayRect = {
            {sheetLeft,  sheetTop   },
            {sheetRight, sheetBottom}
        };
        ImGui::SetNextWindowPos({sheetLeft, sheetTop});
        ImGui::SetNextWindowSize({sheetW, sheetH});
        ImGui::Begin(
            "##CompactSideSheet",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                | inputBlock
        );

        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        float const  rounding = std::round(14.0f * dp);
        playback::ui::paintSurface(
            drawList,
            core::ui::RectF{origin.x, origin.y, sheetW, sheetH},
            rgbaFromImU32(kSideSheetBg),
            rounding,
            rgbaFromImU32(theme::kBorderSubtle),
            1.0f,
            ImDrawFlags_RoundCornersAll
        );

        // Left-edge gutter with centered vertical grabber pill (drag right to dismiss).
        float const gutterX = std::round(12.0f * dp);
        ImGui::SetCursorPos({0.0f, 0.0f});
        auto const sideGrabRes = playback::ui::interact(
            "##sidesheet-grabber",
            core::ui::RectF{origin.x, origin.y, gutterX, sheetH},
            playback::ui::InteractionOptions{.minHitSizePx = gutterX, .advanceCursor = true}
        );
        bool const sideGrabHovered = sideGrabRes.hovered;
        bool const sideGrabActive  = sideGrabRes.held;
        if (ImGui::IsItemActivated()) {
            mDraggingSideSheetHandle = true;
            mSideSheetHandleStartX   = io.MousePos.x;
        }
        if (mDraggingSideSheetHandle) {
            if (sideGrabActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if ((io.MousePos.x - mSideSheetHandleStartX) > 36.0f * dp) {
                    mDraggingSideSheetHandle = false;
                    ctx.commands.setInspectorDrawerOpen(false);
                }
            } else {
                mDraggingSideSheetHandle = false;
            }
        }

        float const grabH   = std::round(38.0f * dp);
        float const grabW   = std::max(3.0f, std::round(3.5f * dp));
        ImU32 const grabCol = mDraggingSideSheetHandle            ? theme::kAccent
                            : (sideGrabHovered || sideGrabActive) ? IM_COL32(0xff, 0xff, 0xff, 0xc8)
                                                                  : IM_COL32(0xff, 0xff, 0xff, 0x55);
        drawList->AddRectFilled(
            {origin.x + (gutterX - grabW) * 0.5f, origin.y + (sheetH - grabH) * 0.5f},
            {origin.x + (gutterX + grabW) * 0.5f, origin.y + (sheetH + grabH) * 0.5f},
            grabCol,
            grabW * 0.5f
        );

        editor.mDetailsPanel.exportPage().setPreviewArea({0.0f, 0.0f}, displaySize, sheetLeft);

        float const sheetPadRight  = std::round(12.0f * dp);
        float const sheetPadTop    = std::round(2.0f * dp);
        float const sheetPadBottom = std::round(12.0f * dp);
        float const contentW       = std::max(1.0f, sheetW - gutterX - sheetPadRight);
        float const contentH       = std::max(1.0f, sheetH - sheetPadTop - sheetPadBottom);

        ImGui::SetCursorPos({gutterX, sheetPadTop});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
        bool closeRequested = false;
        if (ImGui::BeginChild(
                "##CompactSideSheetContent",
                {contentW, contentH},
                ImGuiChildFlags_None,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground
            )) {
            editor.mDetailsPanel.draw(ctx, DetailsPanel::ChromeMode::CompactTabs, &closeRequested);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (closeRequested) {
            ctx.commands.setInspectorDrawerOpen(false);
        }
        ImGui::End();
    }

    // 10. Layer 7: Non-Modal 52% Multi-Track BottomSheet (Board 06 State C) - upper 48% viewport stays live.
    if (mMultiTrackOpen && !solution.timelineRect.empty()) {
        core::ui::RectF const& r = solution.timelineRect;
        editor.mShellOverlayRect = {
            {r.x,       r.y       },
            {r.right(), r.bottom()}
        };
        ImGui::SetNextWindowPos({r.x, r.y});
        ImGui::SetNextWindowSize({r.w, r.h});
        ImGui::Begin(
            "##CompactMultiTrackSheet",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
                | ImGuiWindowFlags_NoBackground | inputBlock
        );

        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        float const  rounding = std::round(14.0f * dp);
        playback::ui::paintSurface(
            drawList,
            core::ui::RectF{origin.x, origin.y, r.w, r.h},
            rgbaFromImU32(kGlassBgSheet),
            rounding,
            rgbaFromImU32(kGlassBorder),
            1.0f,
            ImDrawFlags_RoundCornersTop
        );
        drawList->AddLine({origin.x + rounding, origin.y}, {origin.x + r.w - rounding, origin.y}, kSheetTopEdge, 1.0f);

        // Top grabber bar with centered white handle pill (drag down to close) + right-aligned [Collapse v] pill.
        float const       grabberMarginX = std::round(12.0f * dp);
        float const       grabberH = std::clamp(std::round(22.0f * dp), std::round(20.0f * dp), std::round(26.0f * dp));
        std::string const collapseLabel = "playback.refactorEditor.compactShell.collapse"_tr();
        float const       collapseH     = std::max(std::round(18.0f * dp), grabberH - std::round(6.0f * dp));
        float const       collapseW = measureGlassButtonWidth(collapseLabel.c_str(), std::round(56.0f * dp), true, dp);
        float const       collapseX = std::max(grabberMarginX, r.w - grabberMarginX - collapseW);
        float const       collapseY = std::round((grabberH - collapseH) * 0.5f);

        ImGui::SetCursorPos({grabberMarginX, 0.0f});
        float const grabberW = std::max(1.0f, collapseX - grabberMarginX - std::round(6.0f * dp));
        auto const  grabRes  = playback::ui::interact(
            "##multitrack-grabber",
            core::ui::RectF{origin.x + grabberMarginX, origin.y, grabberW, grabberH},
            playback::ui::InteractionOptions{.minHitSizePx = grabberH, .advanceCursor = true}
        );
        bool const grabHovered = grabRes.hovered;
        bool const grabActive  = grabRes.held;

        if (ImGui::IsItemActivated()) {
            mDraggingMultiTrackHandle = true;
            mMultiTrackHandleStartY   = io.MousePos.y;
        }
        if (mDraggingMultiTrackHandle) {
            if (grabActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if ((io.MousePos.y - mMultiTrackHandleStartY) > 36.0f * dp) {
                    mDraggingMultiTrackHandle = false;
                    setMultiTrackOpen(false);
                }
            } else {
                mDraggingMultiTrackHandle = false;
            }
        }

        float const handleW   = std::round(42.0f * dp);
        float const handleH   = std::max(3.5f, std::round(4.0f * dp));
        float const handleX   = origin.x + std::round((r.w - handleW) * 0.5f);
        float const handleY   = origin.y + std::round((grabberH - handleH) * 0.5f);
        ImU32 const handleCol = mDraggingMultiTrackHandle   ? theme::kAccent
                              : (grabHovered || grabActive) ? IM_COL32(0xff, 0xff, 0xff, 0xd8)
                                                            : IM_COL32(0xff, 0xff, 0xff, 0x96);
        drawList->AddRectFilled({handleX, handleY}, {handleX + handleW, handleY + handleH}, handleCol, handleH * 0.5f);

        ImGui::SetCursorPos({collapseX, collapseY});
        if (glassButton(
                "##multitrack-collapse",
                collapseLabel.c_str(),
                {collapseW, collapseH},
                {.pillShape = true},
                dp,
                ICON_CHEVRON_DOWN,
                collapseLabel.c_str(),
                allowTooltips
            )) {
            setMultiTrackOpen(false);
        }

        drawList->AddLine({origin.x, origin.y + grabberH}, {origin.x + r.w, origin.y + grabberH}, kGlassBorder, 1.0f);

        ImGui::SetCursorPos({0.0f, grabberH});
        editor.mTimelinePanel.draw(
            ctx,
            !popupOpen,
            TimelinePanel::DisplayOptions{.compactSheetMode = true, .showOverviewMinimap = false}
        );
        ImGui::End();
    }

    ImGui::PopStyleVar(2);

    editor.mCompactTimelineExpanded = mMultiTrackOpen;
    mPrevInspectorOpen              = editor.mInspectorDrawerOpen;
    mPrevTimelineExpanded           = editor.mCompactTimelineExpanded;
    mPrevExternalMaximized          = ctx.commands.isViewportMaximized();
}

} // namespace playback::editor::ui
