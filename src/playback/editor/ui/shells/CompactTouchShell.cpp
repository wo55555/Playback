#include "playback/editor/ui/shells/CompactTouchShell.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/StatusBarText.h"
#include "playback/editor/ui/panels/TimelinePanel.h"
#include "playback/editor/ui/panels/ViewportPanel.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/ui/HostUi.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr ImU32 kSheetBg       = IM_COL32(15, 18, 25, 240);
constexpr ImU32 kTrackWellBg   = IM_COL32(12, 15, 21, 224);
constexpr ImU32 kPrimaryGlyph  = IM_COL32(0xf8, 0xfa, 0xfc, 0xff); // #F8FAFC
constexpr ImU32 kExportGold    = IM_COL32(0xf5, 0x9e, 0x0b, 0xc0);
constexpr ImU32 kPlayheadWhite = IM_COL32(0xf8, 0xfa, 0xfc, 0xf2);

constexpr double kRepeatDelaySec     = 0.35;
constexpr double kRepeatSlowSec      = 0.10;
constexpr double kRepeatFastAfterSec = 1.50;
constexpr double kRepeatFastSec      = 0.05;

[[nodiscard]] constexpr core::ui::Rgba8 rgbaFromImU32(ImU32 col) noexcept {
    return core::ui::Rgba8{
        static_cast<uint8_t>((col >> IM_COL32_R_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_G_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_B_SHIFT) & 0xffu),
        static_cast<uint8_t>((col >> IM_COL32_A_SHIFT) & 0xffu),
    };
}

void drawSurfaceCard(ImDrawList* dl, ImVec2 minPos, ImVec2 maxPos, float rounding, ImU32 fill, ImU32 border) {
    core::ui::RectF const rect{minPos.x, minPos.y, maxPos.x - minPos.x, maxPos.y - minPos.y};
    if (rect.empty()) return;
    playback::ui::paintSurface(dl, rect, rgbaFromImU32(fill), rounding, rgbaFromImU32(border), 1.0f);
    if (rect.w > 12.0f && rect.h > 4.0f) {
        float const inset = std::min(rounding * 0.6f, rect.w * 0.3f);
        dl->AddLine(
            {minPos.x + inset, minPos.y + 1.0f},
            {maxPos.x - inset, minPos.y + 1.0f},
            theme::kGlassTopSheen,
            1.0f
        );
    }
}

void drawPencilGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color) {
    float const  half = size * 0.34f;
    ImVec2 const p0{center.x - half, center.y + half};
    ImVec2 const p1{center.x + half * 0.7f, center.y - half * 0.7f};
    ImVec2 const tip{center.x - half * 1.1f, center.y + half * 1.1f};
    dl->AddLine(p0, p1, color, 1.6f);
    dl->AddTriangleFilled(p0, {p0.x + 2.5f, p0.y - 0.5f}, tip, color);
}

void drawCapsuleDivider(ImDrawList* dl, float x, float centerY, float capsuleH) {
    float const halfH = capsuleH * 0.23f;
    dl->AddLine({x, centerY - halfH}, {x, centerY + halfH}, IM_COL32(255, 255, 255, 26), 1.0f);
}

enum class ButtonStyle {
    Flat,
    GlassChip,
    AccentChip,
};

struct PillButtonOptions {
    ButtonStyle                        style{ButtonStyle::GlassChip};
    bool                               enabled{true};
    bool                               active{false};
    bool                               circle{false};
    float                              rounding{14.0f};
    char const*                        icon{nullptr};
    std::optional<widgets::VectorIcon> vectorIcon{std::nullopt};
    bool                               pencilIcon{false};
    char const*                        tooltip{nullptr};
};

bool compactButton(char const* id, char const* label, ImVec2 size, PillButtonOptions const& opts, float s) {
    ImVec2 const minPos = ImGui::GetCursorScreenPos();
    ImVec2 const maxPos{minPos.x + size.x, minPos.y + size.y};
    ImDrawList*  dl = ImGui::GetWindowDrawList();

    ImGui::BeginDisabled(!opts.enabled);
    bool const clicked = ImGui::InvisibleButton(id, size);
    bool const hovered = opts.enabled && ImGui::IsItemHovered();
    bool const held    = opts.enabled && ImGui::IsItemActive();
    ImGui::EndDisabled();

    if (opts.tooltip && *opts.tooltip != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        widgets::itemTooltip(opts.tooltip);
    }

    ImU32 fill     = IM_COL32(0, 0, 0, 0);
    ImU32 border   = IM_COL32(0, 0, 0, 0);
    ImU32 topSheen = IM_COL32(0, 0, 0, 0);
    ImU32 fg       = IM_COL32(0xdc, 0xe3, 0xee, 0xff);
    ImU32 iconCol  = fg;

    switch (opts.style) {
    case ButtonStyle::Flat:
        if (!opts.enabled) {
            fg      = theme::withAlpha(theme::kTextDim, 0x60);
            iconCol = fg;
        } else if (opts.active) {
            fill    = held    ? theme::withAlpha(theme::kAccent, 0x48)
                    : hovered ? theme::withAlpha(theme::kAccent, 0x3a)
                              : theme::withAlpha(theme::kAccent, 0x30);
            border  = theme::withAlpha(theme::kAccent, 0x98);
            fg      = IM_COL32(0xff, 0xff, 0xff, 0xff);
            iconCol = fg;
        } else {
            fill    = held ? IM_COL32(255, 255, 255, 36) : hovered ? IM_COL32(255, 255, 255, 20) : IM_COL32(0, 0, 0, 0);
            fg      = (hovered || held) ? IM_COL32(0xff, 0xff, 0xff, 0xff) : IM_COL32(0xdc, 0xe3, 0xee, 0xff);
            iconCol = fg;
        }
        break;
    case ButtonStyle::GlassChip:
        if (!opts.enabled) {
            fill    = IM_COL32(255, 255, 255, 5);
            border  = IM_COL32(255, 255, 255, 12);
            fg      = theme::withAlpha(theme::kTextDim, 0x60);
            iconCol = fg;
        } else if (opts.active) {
            fill     = theme::withAlpha(theme::kAccent, 0x30);
            border   = theme::withAlpha(theme::kAccent, 0x98);
            topSheen = IM_COL32(255, 255, 255, 24);
            fg       = IM_COL32(0xff, 0xff, 0xff, 0xff);
            iconCol  = fg;
        } else {
            fill     = held    ? IM_COL32(255, 255, 255, 34)
                     : hovered ? IM_COL32(255, 255, 255, 22)
                               : IM_COL32(255, 255, 255, 11);
            border   = (hovered || held) ? theme::kGlassBorderHi : IM_COL32(255, 255, 255, 24);
            topSheen = IM_COL32(255, 255, 255, 18);
            fg       = (hovered || held) ? IM_COL32(0xff, 0xff, 0xff, 0xff) : IM_COL32(0xdc, 0xe3, 0xee, 0xff);
            iconCol  = fg;
        }
        break;
    case ButtonStyle::AccentChip:
        if (!opts.enabled) {
            fill    = IM_COL32(255, 255, 255, 8);
            border  = IM_COL32(255, 255, 255, 16);
            fg      = theme::withAlpha(theme::kTextDim, 0x60);
            iconCol = fg;
        } else {
            fill     = held    ? theme::withAlpha(theme::kAccent, 0x50)
                     : hovered ? theme::withAlpha(theme::kAccent, 0x3c)
                               : theme::withAlpha(theme::kAccent, 0x28);
            border   = theme::withAlpha(theme::kAccent, 0x90);
            topSheen = IM_COL32(255, 255, 255, 30);
            fg       = kPrimaryGlyph;
            iconCol  = theme::kAccentHover;
        }
        break;
    }

    if (opts.circle) {
        float const  radius = std::min(size.x, size.y) * 0.5f;
        ImVec2 const center{(minPos.x + maxPos.x) * 0.5f, (minPos.y + maxPos.y) * 0.5f};
        if ((fill & IM_COL32_A_MASK) != 0) {
            dl->AddCircleFilled(center, radius, fill, 32);
        }
        if ((border & IM_COL32_A_MASK) != 0) {
            dl->AddCircle(center, radius, border, 32, 1.0f);
        }
    } else {
        if ((fill & IM_COL32_A_MASK) != 0) {
            dl->AddRectFilled(minPos, maxPos, fill, opts.rounding);
        }
        if ((border & IM_COL32_A_MASK) != 0) {
            dl->AddRect(minPos, maxPos, border, opts.rounding, 0, 1.0f);
        }
        if ((topSheen & IM_COL32_A_MASK) != 0 && size.x > 16.0f * s) {
            float const inset = std::min(opts.rounding * 0.6f, size.x * 0.25f);
            dl->AddLine({minPos.x + inset, minPos.y + 1.0f}, {maxPos.x - inset, minPos.y + 1.0f}, topSheen, 1.0f);
        }
    }

    bool const hasIcon = (opts.icon != nullptr && *opts.icon != '\0') || opts.vectorIcon.has_value() || opts.pencilIcon;
    bool const hasLabel = (label != nullptr && *label != '\0');
    float const vecBox  = std::min(size.y * 0.78f, std::max(28.0f * s, ImGui::GetFontSize() * 1.65f));
    float const iconW =
        opts.vectorIcon.has_value() ? vecBox * 0.62f : (hasIcon ? std::max(14.0f * s, metrics::iconGlyph()) : 0.0f);
    float const  gap    = (hasIcon && hasLabel) ? (opts.vectorIcon.has_value() ? 7.0f * s : 6.0f * s) : 0.0f;
    ImVec2 const textSz = hasLabel ? ImGui::CalcTextSize(label) : ImVec2{0.0f, 0.0f};
    float const  totalW = iconW + gap + textSz.x;
    float        curX   = minPos.x + (size.x - totalW) * 0.5f;
    float const  midY   = (minPos.y + maxPos.y) * 0.5f;

    if (opts.vectorIcon.has_value()) {
        widgets::drawVectorIcon(dl, {curX + iconW * 0.5f, midY}, vecBox, iconCol, *opts.vectorIcon);
        curX += iconW + gap;
    } else if (opts.icon != nullptr && *opts.icon != '\0') {
        ImVec2 const glyphSz = ImGui::CalcTextSize(opts.icon);
        dl->AddText({curX + (iconW - glyphSz.x) * 0.5f, midY - glyphSz.y * 0.5f}, iconCol, opts.icon);
        curX += iconW + gap;
    } else if (opts.pencilIcon) {
        drawPencilGlyph(dl, {curX + iconW * 0.5f, midY}, 14.0f * s, iconCol);
        curX += iconW + gap;
    }

    if (hasLabel) {
        dl->AddText({curX, midY - textSz.y * 0.5f}, fg, label);
    }

    return opts.enabled && clicked;
}

bool drawGlowingPlayButton(char const* id, float diameter, bool paused, bool enabled, float s, char const* tooltip) {
    ImVec2 const minPos = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {diameter, diameter});
    bool const hovered = enabled && ImGui::IsItemHovered();
    bool const held    = enabled && ImGui::IsItemActive();
    ImGui::EndDisabled();

    if (tooltip && *tooltip != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        widgets::itemTooltip(tooltip);
    }

    ImVec2 const center{minPos.x + diameter * 0.5f, minPos.y + diameter * 0.5f};
    float const  radius = diameter * 0.5f;
    ImDrawList*  dl     = ImGui::GetWindowDrawList();

    if (enabled) {
        int const glowAlpha = held ? 0x5c : (hovered ? 0x48 : 0x36);
        dl->AddCircleFilled(center, radius + 3.0f * s, theme::withAlpha(theme::kAccent, glowAlpha), 36);
    }

    ImU32 const fill = !enabled ? theme::withAlpha(theme::kAccent, 0x55)
                     : held     ? theme::kButtonPrimaryActive
                     : hovered  ? theme::kButtonPrimaryHover
                                : theme::kAccent;
    dl->AddCircleFilled(center, radius, fill, 36);

    if (enabled) {
        dl->PathArcTo(center, std::max(1.0f, radius - 1.2f), -2.5f, -0.64f, 16);
        dl->PathStroke(IM_COL32(255, 255, 255, 68), ImDrawFlags_None, 1.15f);
    }

    dl->AddCircle(center, radius, theme::withAlpha(theme::kButtonPrimaryBorder, 0x90), 36, 1.0f);

    ImU32 const glyphCol = enabled ? kPrimaryGlyph : theme::withAlpha(theme::kTextDim, 0x60);
    widgets::drawVectorIcon(
        dl,
        center,
        diameter * 0.86f,
        glyphCol,
        paused ? widgets::VectorIcon::Play : widgets::VectorIcon::Pause
    );

    return enabled && clicked;
}

void applyStepTick(
    EditorShellPanels&        panels,
    EditorFrameContext const& ctx,
    int                       delta,
    int                       totalTicks,
    bool                      previewPausePending
) {
    if (!ctx.state.paused && !previewPausePending) {
        ctx.submitAction({playback::state::EditorActionType::TogglePause});
    }
    int const cur    = panels.timeline.displayTick(ctx);
    int const target = static_cast<int>(std::clamp<int64_t>(int64_t{cur} + delta, 0, std::max(0, totalTicks)));
    if (target != cur) {
        panels.timeline.seekTo(ctx, target);
    }
}

void drawTransportCluster(
    EditorShellPanels&        panels,
    EditorFrameContext const& ctx,
    float                     s,
    float                     stepSide,
    float                     playDiameter,
    float                     gap,
    int                       totalTicks,
    bool                      allowInput,
    bool&                     repeatUsed,
    auto&                     stepRepeat,
    bool                      previewPausePending,
    bool*                     outAnyActive = nullptr
) {
    struct StepDef {
        int         delta;
        char const* id;
        char const* label;
    };
    static constexpr std::array<StepDef, 2> kLeftSteps{
        {
         {-5, "##step-m5", "-5"},
         {-1, "##step-m1", "-1"},
         }
    };
    static constexpr std::array<StepDef, 2> kRightSteps{
        {
         {+1, "##step-p1", "+1"},
         {+5, "##step-p5", "+5"},
         }
    };

    ImVec2 const clusterOrigin = ImGui::GetCursorScreenPos();
    float const  stepOffsetY   = (playDiameter - stepSide) * 0.5f;
    float        curX          = clusterOrigin.x;

    auto drawStepBtn = [&](StepDef const& def) {
        int const  cur     = panels.timeline.displayTick(ctx);
        bool const atBound = (def.delta < 0 && cur <= 0) || (def.delta > 0 && cur >= totalTicks);
        bool const enabled = allowInput && !atBound;
        ImGui::SetCursorScreenPos({curX, clusterOrigin.y + stepOffsetY});
        compactButton(
            def.id,
            def.label,
            {stepSide, stepSide},
            {.style = ButtonStyle::Flat, .enabled = enabled, .circle = true},
            s
        );

        bool const   hovered = ImGui::IsItemHovered();
        bool const   active  = ImGui::IsItemActive();
        double const now     = ImGui::GetTime();
        if (outAnyActive && active) {
            *outAnyActive = true;
        }

        if (enabled && ImGui::IsItemActivated()) {
            stepRepeat.delta             = def.delta;
            stepRepeat.pressTimeSec      = now;
            stepRepeat.lastRepeatTimeSec = now;
            applyStepTick(panels, ctx, def.delta, totalTicks, previewPausePending);
            repeatUsed = true;
        } else if (stepRepeat.delta == def.delta) {
            if (!enabled || !active || !hovered || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                stepRepeat = {};
            } else {
                repeatUsed        = true;
                double const held = now - stepRepeat.pressTimeSec;
                double const rate = (held >= kRepeatFastAfterSec) ? kRepeatFastSec : kRepeatSlowSec;
                if (held >= kRepeatDelaySec && (now - stepRepeat.lastRepeatTimeSec) >= rate) {
                    stepRepeat.lastRepeatTimeSec = now;
                    applyStepTick(panels, ctx, def.delta, totalTicks, previewPausePending);
                }
            }
        }
        curX += stepSide + gap;
    };

    for (auto const& def : kLeftSteps) {
        drawStepBtn(def);
    }

    ImGui::SetCursorScreenPos({curX, clusterOrigin.y});
    std::string const playTip =
        ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr() : "playback.refactorEditor.timeline.pause"_tr();
    if (drawGlowingPlayButton("##transport-play", playDiameter, ctx.state.paused, allowInput, s, playTip.c_str())
        && !previewPausePending) {
        ctx.submitAction({playback::state::EditorActionType::TogglePause});
    }
    if (outAnyActive && ImGui::IsItemActive()) {
        *outAnyActive = true;
    }
    curX += playDiameter + gap;

    for (auto const& def : kRightSteps) {
        drawStepBtn(def);
    }
}

void drawTickChip(
    EditorFrameContext const& ctx,
    float                     width,
    float                     height,
    float                     rounding,
    int                       currentTick,
    int                       totalTicks,
    float                     s,
    bool                      allowInput
) {
    std::string const label = "playback.refactorEditor.transport.tickUnit"_tr(currentTick);
    if (compactButton(
            "##compact-tick-chip",
            label.c_str(),
            {width, height},
            {.style = ButtonStyle::GlassChip, .enabled = allowInput, .rounding = rounding, .pencilIcon = true},
            s
        )) {
        ctx.dispatch(
            state::editor::actions::OpenTickInput{
                state::editor::TickInputTarget::Playhead,
                currentTick,
                0,
                totalTicks,
            }
        );
    }
}

struct KeyframeActionState {
    bool        canUpdateAtTick{false};
    bool        canAddAtTick{false};
    std::string targetCamId;
    std::string addKeyBlocked;
};

KeyframeActionState resolveKeyframeAction(EditorFrameContext const& ctx, int currentTick, bool exportActive) {
    KeyframeActionState out{};
    auto const          project    = ctx.state.project;
    bool const          hasProject = project != nullptr;
    out.addKeyBlocked              = ctx.ui.timelineCapabilities.addCameraKeyframeBlockedReason;
    bool keyExistsAtTick           = false;
    if (hasProject && !exportActive) {
        auto const target = state::editing::ClipOps::resolveCameraKeyframeTarget(*project, ctx.selection, currentTick);
        if (target.block == state::editing::ClipOps::CameraKeyframeBlock::KeyframeExists) {
            out.targetCamId = state::editing::ClipOps::resolveKeyframeTargetCamera(*project, ctx.selection);
            keyExistsAtTick = !out.targetCamId.empty();
        }
    }
    out.canUpdateAtTick = hasProject && !exportActive && keyExistsAtTick;
    out.canAddAtTick    = hasProject && !exportActive && out.addKeyBlocked.empty();
    return out;
}

void dispatchKeyframeAction(EditorFrameContext const& ctx, KeyframeActionState const& kfState, int currentTick) {
    if (kfState.canUpdateAtTick) {
        playback::state::EditorAction action{playback::state::EditorActionType::CaptureKeyframeFromView};
        action.id   = kfState.targetCamId;
        action.tick = currentTick;
        ctx.submitAction(std::move(action));
    } else {
        ctx.dispatch(state::editor::actions::AddCameraKeyframeAtPlayhead{});
    }
}

void drawKeyframeActionButton(
    EditorFrameContext const&  ctx,
    KeyframeActionState const& kfState,
    std::string const&         label,
    float                      width,
    float                      height,
    float                      rounding,
    int                        currentTick,
    bool                       exportActive,
    float                      s
) {
    bool const        enabled = kfState.canUpdateAtTick || kfState.canAddAtTick;
    std::string const tip =
        !enabled ? (exportActive ? "playback.refactorEditor.timeline.whyExporting"_tr() : kfState.addKeyBlocked)
                 : (kfState.canUpdateAtTick ? label : "playback.refactorEditor.compactShell.addKeyframeTooltip"_tr());

    if (compactButton(
            "##compact-keyframe-btn",
            label.c_str(),
            {width, height},
            {.style    = ButtonStyle::AccentChip,
             .enabled  = enabled,
             .rounding = rounding,
             .icon     = ICON_ADD_KEYFRAME,
             .tooltip  = tip.c_str()},
            s
        )) {
        dispatchKeyframeAction(ctx, kfState, currentTick);
    }
}

bool drawTimelineVisibilityButton(bool hidden, float size, float s) {
    std::string const tip = hidden ? "playback.refactorEditor.compact.showTimeline"_tr()
                                   : "playback.refactorEditor.compact.hideTimeline"_tr();
    ImVec2 const pos = ImGui::GetCursorScreenPos();
    bool const clicked = compactButton(
        "##tl-visibility",
        nullptr,
        {size, size},
        {.style = ButtonStyle::Flat, .active = hidden, .circle = true, .tooltip = tip.c_str()},
        s
    );
    auto* const dl = ImGui::GetWindowDrawList();
    float const x = pos.x + size * 0.5f;
    float const y = pos.y + size * 0.5f;
    float const stroke = std::max(1.0f, 2.0f * s);
    ImU32 const color = hidden ? theme::kAccentHover : theme::kText;
    for (float const h : {-10.0f * s, 10.0f * s}) {
        dl->AddBezierCubic(
            {x - 12 * s, y}, {x - 5 * s, y + h}, {x + 5 * s, y + h}, {x + 12 * s, y}, color, stroke
        );
    }
    dl->AddCircleFilled({x, y}, 3.5f * s, color);
    if (hidden) dl->AddLine({x - 10 * s, y - 10 * s}, {x + 10 * s, y + 10 * s}, color, stroke);
    return clicked;
}

void drawPreviewKeyframeCircleButton(
    EditorFrameContext const& ctx,
    float                     side,
    int                       currentTick,
    bool                      exportActive,
    bool                      allowInput,
    float                     s,
    bool*                     outActive
) {
    KeyframeActionState const kfState = resolveKeyframeAction(ctx, currentTick, exportActive);
    bool const                enabled = allowInput && (kfState.canUpdateAtTick || kfState.canAddAtTick);

    if (kfState.canUpdateAtTick) {
        std::string const label = "playback.refactorEditor.compact.updateKeyframe"_tr();
        std::string const tip =
            !enabled ? (exportActive ? "playback.refactorEditor.timeline.whyExporting"_tr() : kfState.addKeyBlocked)
                     : label;

        ImVec2 const minPos = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(!enabled);
        bool const clicked = ImGui::InvisibleButton("##compact-keyframe-btn", {side, side});
        bool const hovered = enabled && ImGui::IsItemHovered();
        bool const held    = enabled && ImGui::IsItemActive();
        ImGui::EndDisabled();
        if (outActive && ImGui::IsItemActive()) {
            *outActive = true;
        }
        if (!tip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            widgets::itemTooltip(tip.c_str());
        }

        ImVec2 const center{minPos.x + side * 0.5f, minPos.y + side * 0.5f};
        float const  radius = side * 0.5f;
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        if (enabled) {
            int const glowAlpha = held ? 0x5c : (hovered ? 0x4c : 0x38);
            dl->AddCircleFilled(center, radius + 3.0f * s, IM_COL32(0x1e, 0xa8, 0x8a, glowAlpha), 32);
        }
        ImU32 const fill = !enabled ? IM_COL32(0x1e, 0xa8, 0x8a, 0x55)
                         : held     ? IM_COL32(0x1e, 0xa8, 0x8a, 0xff)
                         : hovered  ? IM_COL32(0x1e, 0xa8, 0x8a, 0xf5)
                                    : IM_COL32(0x1e, 0xa8, 0x8a, 0xe8);
        dl->AddCircleFilled(center, radius, fill, 32);
        dl->AddCircle(center, radius, IM_COL32(0x6e, 0xe7, 0xb7, enabled ? 0xb0 : 0x40), 32, 1.0f);

        ImVec2 const glyphSz  = ImGui::CalcTextSize(ICON_KEYFRAME);
        ImU32 const  glyphCol = enabled ? IM_COL32(0xff, 0xff, 0xff, 0xff) : theme::withAlpha(theme::kTextDim, 0x60);
        dl->AddText({center.x - glyphSz.x * 0.5f, center.y - glyphSz.y * 0.5f}, glyphCol, ICON_KEYFRAME);

        if (enabled && clicked) {
            dispatchKeyframeAction(ctx, kfState, currentTick);
        }
        return;
    }

    std::string const tip =
        !enabled ? (exportActive ? "playback.refactorEditor.timeline.whyExporting"_tr() : kfState.addKeyBlocked)
                 : "playback.refactorEditor.compactShell.addKeyframeTooltip"_tr();
    bool const clicked = compactButton(
        "##compact-keyframe-btn",
        nullptr,
        {side, side},
        {.style   = ButtonStyle::AccentChip,
         .enabled = enabled,
         .circle  = true,
         .icon    = ICON_ADD_KEYFRAME,
         .tooltip = tip.c_str()},
        s
    );
    if (outActive && ImGui::IsItemActive()) {
        *outActive = true;
    }
    if (clicked) {
        dispatchKeyframeAction(ctx, kfState, currentTick);
    }
}

void drawPreviewTimelineWell(
    EditorShellPanels&                  panels,
    EditorFrameContext const&           ctx,
    ImDrawList*                         dl,
    ImVec2                              wellLocalPos,
    float                               wellW,
    float                               wellH,
    int                                 currentTick,
    int                                 totalTicks,
    bool                                allowInput,
    float                               s,
    core::ui::CompactTimelineZoomModel& zoomModel,
    bool&                               scrubbingSlider,
    bool&                               panningScrollbar,
    float&                              scrollbarDragOffsetNorm,
    int&                                lastObservedTick,
    bool*                               outActive
) {
    ImGuiIO const& io     = ImGui::GetIO();
    ImVec2 const   winPos = ImGui::GetWindowPos();
    ImVec2 const   wellMin{winPos.x + wellLocalPos.x, winPos.y + wellLocalPos.y};
    ImVec2 const   wellMax{wellMin.x + wellW, wellMin.y + wellH};
    float const    wellRounding = 10.0f * s;

    dl->AddRectFilled(wellMin, wellMax, IM_COL32(10, 13, 19, 212), wellRounding);
    dl->AddRect(wellMin, wellMax, theme::kGlassBorder, wellRounding, 0, 1.0f);

    float const trackPadX   = 6.0f * s;
    float const trackMinX   = wellMin.x + trackPadX;
    float const trackMaxX   = std::max(trackMinX + 1.0f, wellMax.x - trackPadX);
    float const trackW      = trackMaxX - trackMinX;
    float const scrollPadX  = 6.0f * s;
    float const scrollMinX  = wellMin.x + scrollPadX;
    float const scrollMaxX  = std::max(scrollMinX + 1.0f, wellMax.x - scrollPadX);
    float const scrollW     = scrollMaxX - scrollMinX;
    float const totalTicksF = static_cast<float>(totalTicks);

    bool const gestureInWell = allowInput && (ctx.gesture.pinchActive || ctx.gesture.twoFingerPanActive)
                            && ctx.gesture.pinchCenterX >= wellMin.x && ctx.gesture.pinchCenterX <= wellMax.x
                            && ctx.gesture.pinchCenterY >= wellMin.y && ctx.gesture.pinchCenterY <= wellMax.y;
    if (gestureInWell) {
        scrubbingSlider  = false;
        panningScrollbar = false;
        if (ctx.gesture.pinchActive && ctx.gesture.pinchScaleDelta > 0.0f) {
            float const focalNorm = std::clamp((ctx.gesture.pinchCenterX - trackMinX) / trackW, 0.0f, 1.0f);
            zoomModel.applyPinch(ctx.gesture.pinchScaleDelta, focalNorm, totalTicksF);
        }
        if (ctx.gesture.twoFingerPanActive) {
            zoomModel.panByNorm(-ctx.gesture.panDeltaX / trackW, totalTicksF);
        }
    }

    ImGui::SetCursorPos(wellLocalPos);
    bool const clicked    = ImGui::InvisibleButton("##compact-preview-well", {wellW, wellH});
    bool const wellActive = allowInput && ImGui::IsItemActive();
    if (outActive && wellActive) {
        *outActive = true;
    }

    auto const seekAtX = [&](float x) {
        float const norm = std::clamp((x - trackMinX) / trackW, 0.0f, 1.0f);
        auto const  tick = std::llround(zoomModel.normToTick(norm, totalTicksF));
        lastObservedTick = static_cast<int>(std::clamp<int64_t>(tick, 0, totalTicks));
        panels.timeline.seekTo(ctx, lastObservedTick);
    };
    float const  scrollBarBot = wellMax.y - 3.0f * s;
    float const  scrollBarTop = scrollBarBot - 3.0f * s;
    ImVec2 const tapPos       = io.MouseClickedPos[ImGuiMouseButton_Left];
    bool         tapped       = false;
    if (!allowInput || ctx.gesture.suppressSinglePointer) {
        scrubbingSlider  = false;
        panningScrollbar = false;
    } else if (!gestureInWell) {
        if (ImGui::IsItemActivated()) {
            // Keep the scrollbar's touch padding below the largest outlined keyframe diamond.
            if (zoomModel.isZoomed() && tapPos.y >= scrollBarTop - 2.0f * s) {
                panningScrollbar      = true;
                scrubbingSlider       = false;
                auto const  thumb     = zoomModel.scrollbarThumb(totalTicksF);
                float const thumbX0   = scrollMinX + thumb.startNorm * scrollW;
                float const thumbX1   = scrollMinX + thumb.endNorm * scrollW;
                float const clickNorm = std::clamp((io.MousePos.x - scrollMinX) / scrollW, 0.0f, 1.0f);
                if (io.MousePos.x >= thumbX0 && io.MousePos.x <= thumbX1) {
                    scrollbarDragOffsetNorm = clickNorm - thumb.startNorm;
                } else {
                    scrollbarDragOffsetNorm = (thumb.endNorm - thumb.startNorm) * 0.5f;
                }
            } else {
                scrubbingSlider  = true;
                panningScrollbar = false;
            }
        }

        if (panningScrollbar) {
            if (wellActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                float const pointerNorm = std::clamp((io.MousePos.x - scrollMinX) / scrollW, 0.0f, 1.0f);
                zoomModel.panToThumbStartNorm(pointerNorm - scrollbarDragOffsetNorm, totalTicksF);
            } else {
                panningScrollbar = false;
            }
        }

        if (scrubbingSlider) {
            // Wait for the drag threshold so a tap never seeks past a key or pans at a zoomed edge.
            float const threshold = std::max(io.MouseDragThreshold, ctx.uiMetrics.touchExtraPaddingPx);
            float const dx        = io.MousePos.x - tapPos.x;
            float const dy        = io.MousePos.y - tapPos.y;
            bool const  dragged   = std::max(io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left], dx * dx + dy * dy)
                                 >= threshold * threshold;
            if (!wellActive || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (clicked && dragged) seekAtX(io.MousePos.x);
                tapped          = clicked && !dragged;
                scrubbingSlider = false;
            } else if (dragged) {
                if (zoomModel.isZoomed()) {
                    float const edgeZone = std::min(22.0f * s, trackW * 0.14f);
                    if (io.MousePos.x < trackMinX + edgeZone) {
                        float const strength =
                            std::clamp((trackMinX + edgeZone - io.MousePos.x) / edgeZone, 0.0f, 1.5f);
                        zoomModel.panByNorm(-strength * 0.55f * io.DeltaTime, totalTicksF);
                    } else if (io.MousePos.x > trackMaxX - edgeZone) {
                        float const strength =
                            std::clamp((io.MousePos.x - (trackMaxX - edgeZone)) / edgeZone, 0.0f, 1.5f);
                        zoomModel.panByNorm(+strength * 0.55f * io.DeltaTime, totalTicksF);
                    }
                }
                seekAtX(io.MousePos.x);
            }
        }
    }

    dl->PushClipRect(wellMin, wellMax, true);

    auto const  view         = zoomModel.viewRange(totalTicksF);
    float const visibleTicks = std::max(1.0f, view.endTick - view.startTick);
    auto const  tickToX      = [&](float tick) -> float {
        return trackMinX + ((tick - view.startTick) / visibleTicks) * trackW;
    };

    // Ruler ticks & timestamps.
    auto const  intervals = core::ui::CompactTimelineZoomModel::chooseRulerIntervals(visibleTicks, trackW, 76.0f * s);
    ImFont*     font      = ImGui::GetFont();
    float const rulerFontSize = std::max(10.0f, ImGui::GetFontSize() * 0.76f);
    auto const [firstMinor, lastTick, step] = zoomModel.rulerBounds(view, totalTicks, intervals);
    float nextLabelMinX                     = wellMin.x - 100.0f;

    for (int64_t tick = firstMinor; step > 0 && tick <= lastTick; tick += step) {
        float const tx = tickToX(static_cast<float>(tick));
        if (tx < wellMin.x - 1.0f || tx > wellMax.x + 1.0f) continue;
        bool const isMajor = (tick % intervals.majorTicks) == 0;
        if (isMajor) {
            dl->AddLine({tx, wellMin.y + 1.0f}, {tx, wellMin.y + 6.5f * s}, IM_COL32(255, 255, 255, 76), 1.0f);
            std::string const label = widgets::formatTickCompact(static_cast<int>(tick));
            ImVec2 const      lSz   = font->CalcTextSizeA(rulerFontSize, FLT_MAX, 0.0f, label.c_str());
            if (tx >= nextLabelMinX && (tx + 3.0f * s + lSz.x) <= (wellMax.x - 4.0f * s)) {
                dl->AddText(
                    font,
                    rulerFontSize,
                    {tx + 3.0f * s, wellMin.y + 2.0f * s},
                    IM_COL32(0x94, 0xa3, 0xb8, 0xd8),
                    label.c_str()
                );
                nextLabelMinX = tx + 3.0f * s + lSz.x + 8.0f * s;
            }
        } else {
            dl->AddLine({tx, wellMin.y + 1.0f}, {tx, wellMin.y + 4.0f * s}, IM_COL32(255, 255, 255, 34), 1.0f);
        }
    }

    // Track rail, progress fill, export range & camera keyframes.
    bool const  zoomed = zoomModel.isZoomed();
    float const trackY = wellMin.y + (zoomed ? 24.5f * s : 26.5f * s);
    float const trackH = 4.0f * s;
    float const xStart = tickToX(0.0f);
    float const xEnd   = tickToX(totalTicksF);
    float const playX  = tickToX(static_cast<float>(currentTick));

    dl->AddRectFilled(
        {xStart, trackY - trackH * 0.5f},
        {xEnd, trackY + trackH * 0.5f},
        IM_COL32(255, 255, 255, 30),
        trackH * 0.5f
    );
    dl->AddRectFilled(
        {xStart, trackY - trackH * 0.5f},
        {playX, trackY + trackH * 0.5f},
        theme::withAlpha(theme::kAccent, 0xb8),
        trackH * 0.5f
    );

    if (ctx.ui.exportUi.startTick && ctx.ui.exportUi.endTick) {
        int const   sTick        = std::clamp(*ctx.ui.exportUi.startTick, 0, totalTicks);
        int const   eTick        = std::clamp(*ctx.ui.exportUi.endTick, 0, totalTicks);
        float const ex0          = tickToX(static_cast<float>(std::min(sTick, eTick)));
        float const ex1          = tickToX(static_cast<float>(std::max(sTick, eTick)));
        float const exMax        = std::max(ex0 + 2.0f, ex1);
        float const endLineHalfH = 6.5f * s;
        ImU32 const exportEndCol = IM_COL32(0xf5, 0x9e, 0x0b, 0xf0);
        dl->AddRectFilled(
            {ex0, trackY - trackH * 0.5f - 1.0f * s},
            {exMax, trackY + trackH * 0.5f + 1.0f * s},
            kExportGold,
            trackH * 0.5f
        );
        dl->AddLine({ex0, trackY - endLineHalfH}, {ex0, trackY + endLineHalfH}, exportEndCol, 1.5f * s);
        dl->AddLine({exMax, trackY - endLineHalfH}, {exMax, trackY + endLineHalfH}, exportEndCol, 1.5f * s);
    }

    float const hitRadius      = ctx.uiMetrics.keyframeHitRadiusPx;
    float       bestDistanceSq = hitRadius * hitRadius;
    std::optional<state::editing::model::SelectedKeyframe> tappedKey;
    if (auto const& project = ctx.state.project) {
        constexpr ImU32 kPreviewKeyframeCol = IM_COL32(0x4a, 0xde, 0xb0, 0xf2);
        for (auto const& cam : project->cameras) {
            if (!cam.enabled) continue;
            for (auto const& [tick, kf] : cam.keysByTick) {
                (void)kf;
                float const kx = tickToX(static_cast<float>(tick));
                if (kx < wellMin.x - 8.0f * s || kx > wellMax.x + 8.0f * s) continue;
                bool const   atPlayhead = (tick == currentTick);
                float const  dR         = atPlayhead ? 5.6f * s : 4.2f * s;
                if (tapped && kx + dR >= wellMin.x && kx - dR <= wellMax.x) {
                    float const dx         = tapPos.x - kx;
                    float const dy         = tapPos.y - trackY;
                    float const distanceSq = dx * dx + dy * dy;
                    if (distanceSq <= bestDistanceSq) {
                        bestDistanceSq = distanceSq;
                        tappedKey      = state::editing::model::SelectedKeyframe{cam.id, tick};
                    }
                }
                ImVec2 const pts[4]{
                    {kx,      trackY - dR},
                    {kx + dR, trackY     },
                    {kx,      trackY + dR},
                    {kx - dR, trackY     },
                };
                dl->AddConvexPolyFilled(pts, 4, kPreviewKeyframeCol);
                dl->AddPolyline(
                    pts,
                    4,
                    atPlayhead ? IM_COL32(0xff, 0xff, 0xff, 0xf5) : theme::kKeyframeOutline,
                    ImDrawFlags_Closed,
                    atPlayhead ? 1.6f * s : 1.2f * s
                );
            }
        }
    }

    if (tappedKey) {
        ctx.selection.select(*tappedKey);
        if (ctx.ui.autoPreviewEnabled) {
            state::EditorAction preview{state::EditorActionType::SetPreviewCamera};
            preview.id = tappedKey->trackId;
            ctx.submitAction(std::move(preview));
        }
        panels.timeline.seekTo(ctx, tappedKey->tick);
        lastObservedTick = tappedKey->tick;
        ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
    } else if (tapped) {
        seekAtX(tapPos.x);
    }

    // Bottom 3*s viewport pan scrollbar when zoomed.
    if (zoomed) {
        auto const thumb = zoomModel.scrollbarThumb(totalTicksF);
        dl->AddRectFilled(
            {scrollMinX, scrollBarTop},
            {scrollMaxX, scrollBarBot},
            IM_COL32(255, 255, 255, 22),
            1.5f * s
        );
        float const rawX0   = scrollMinX + thumb.startNorm * scrollW;
        float const rawX1   = scrollMinX + thumb.endNorm * scrollW;
        float const thumbX1 = std::min(scrollMaxX, std::max(rawX0 + 10.0f * s, rawX1));
        float const thumbX0 = std::max(scrollMinX, std::min(rawX0, thumbX1 - 10.0f * s));
        ImU32 const thumbCol =
            panningScrollbar ? theme::withAlpha(theme::kAccentHover, 0xe8) : theme::withAlpha(theme::kAccent, 0xc8);
        dl->AddRectFilled({thumbX0, scrollBarTop}, {thumbX1, scrollBarBot}, thumbCol, 1.5f * s);
    }

    // NLE vertical playhead needle + top pentagon/shield cap (stops above scrollbar when zoomed).
    float const  headTopY = wellMin.y + 1.0f;
    float const  headBotY = zoomed ? (scrollBarTop - 2.0f * s) : (wellMax.y - 2.0f * s);
    float const  capHalfW = 4.8f * s;
    float const  capSideY = headTopY + 3.0f * s;
    float const  capTipY  = capSideY + 5.0f * s;
    ImVec2 const capPts[5]{
        {playX - capHalfW, headTopY},
        {playX + capHalfW, headTopY},
        {playX + capHalfW, capSideY},
        {playX,            capTipY },
        {playX - capHalfW, capSideY},
    };
    dl->AddLine({playX, capTipY - 1.0f * s}, {playX, headBotY}, IM_COL32(8, 10, 15, 160), 3.6f * s);
    dl->AddPolyline(capPts, 5, IM_COL32(8, 10, 15, 170), ImDrawFlags_Closed, 1.5f * s);
    dl->AddLine({playX, capTipY - 1.0f * s}, {playX, headBotY}, kPlayheadWhite, 2.0f * s);
    dl->AddConvexPolyFilled(capPts, 5, kPlayheadWhite);

    dl->PopClipRect();
}

void drawPreviewZoomPill(
    ImDrawList*                         dl,
    ImVec2                              localPos,
    float                               pillW,
    float                               pillH,
    int                                 currentTick,
    int                                 totalTicks,
    bool                                allowInput,
    float                               s,
    core::ui::CompactTimelineZoomModel& zoomModel,
    bool*                               outActive
) {
    ImVec2 const winPos = ImGui::GetWindowPos();
    ImVec2 const pillMin{winPos.x + localPos.x, winPos.y + localPos.y};
    ImVec2 const pillMax{pillMin.x + pillW, pillMin.y + pillH};
    float const  rounding = pillH * 0.5f;

    dl->AddRectFilled(pillMin, pillMax, IM_COL32(255, 255, 255, 11), rounding);
    dl->AddRect(pillMin, pillMax, theme::kGlassBorder, rounding, 0, 1.0f);

    float const minusW      = 30.0f * s;
    float const resetW      = pillW - minusW * 2.0f;
    float const plusW       = minusW;
    float const totalTicksF = static_cast<float>(totalTicks);
    bool const  zoomed      = zoomModel.isZoomed();

    auto drawSegment = [&](char const* id,
                           char const* label,
                           float       segX,
                           float       segW,
                           bool        enabled,
                           ImU32       textCol,
                           ImU32       activeBg,
                           char const* tip) -> bool {
        ImVec2 const minPos{winPos.x + segX, winPos.y + localPos.y};
        ImVec2 const maxPos{minPos.x + segW, minPos.y + pillH};
        ImGui::SetCursorPos({segX, localPos.y});
        ImGui::BeginDisabled(!enabled);
        bool const clicked = ImGui::InvisibleButton(id, {segW, pillH});
        bool const hovered = enabled && ImGui::IsItemHovered();
        bool const held    = enabled && ImGui::IsItemActive();
        ImGui::EndDisabled();
        if (outActive && ImGui::IsItemActive()) {
            *outActive = true;
        }
        if (tip && *tip != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            widgets::itemTooltip(tip);
        }

        ImU32 const bg = held ? IM_COL32(255, 255, 255, 34) : hovered ? IM_COL32(255, 255, 255, 18) : activeBg;
        if ((bg & IM_COL32_A_MASK) != 0) {
            dl->AddRectFilled(
                {minPos.x + 1.0f, minPos.y + 1.0f},
                {maxPos.x - 1.0f, maxPos.y - 1.0f},
                bg,
                rounding * 0.7f
            );
        }

        ImVec2 const tSz = ImGui::CalcTextSize(label);
        ImU32 const  fg  = !enabled ? theme::withAlpha(theme::kTextDim, 0x55)
                                    : ((hovered || held) && !zoomed ? kPrimaryGlyph : textCol);
        dl->AddText({minPos.x + (segW - tSz.x) * 0.5f, minPos.y + (pillH - tSz.y) * 0.5f}, fg, label);
        return enabled && clicked;
    };

    float             curX       = localPos.x;
    std::string const zoomOutTip = "playback.refactorEditor.compactShell.zoomOut"_tr();
    if (drawSegment(
            "##preview-zoom-out",
            "-",
            curX,
            minusW,
            allowInput && zoomModel.zoom() > (core::ui::CompactTimelineZoomModel::kMinZoom + 1e-4f),
            IM_COL32(0xdc, 0xe3, 0xee, 0xff),
            IM_COL32(0, 0, 0, 0),
            zoomOutTip.c_str()
        )) {
        zoomModel.zoomOut(static_cast<float>(currentTick), totalTicksF);
    }
    curX += minusW;
    dl->AddLine(
        {winPos.x + curX, pillMin.y + 7.0f * s},
        {winPos.x + curX, pillMax.y - 7.0f * s},
        IM_COL32(255, 255, 255, 22),
        1.0f
    );

    char        zoomLabel[16]{};
    float const z = zoomModel.zoom();
    if (std::abs(z - std::round(z)) < 0.05f) {
        std::snprintf(zoomLabel, sizeof(zoomLabel), "%dx", static_cast<int>(std::lround(z)));
    } else {
        std::snprintf(zoomLabel, sizeof(zoomLabel), "%.1fx", z);
    }
    std::string const zoomResetTip = "playback.refactorEditor.compactShell.zoomReset"_tr();
    if (drawSegment(
            "##preview-zoom-reset",
            zoomLabel,
            curX,
            resetW,
            allowInput && zoomed,
            zoomed ? theme::kAccentHover : theme::kTextSecondary,
            zoomed ? theme::withAlpha(theme::kAccent, 0x24) : IM_COL32(0, 0, 0, 0),
            zoomResetTip.c_str()
        )) {
        zoomModel.resetZoom();
    }
    curX += resetW;
    dl->AddLine(
        {winPos.x + curX, pillMin.y + 7.0f * s},
        {winPos.x + curX, pillMax.y - 7.0f * s},
        IM_COL32(255, 255, 255, 22),
        1.0f
    );

    std::string const zoomInTip = "playback.refactorEditor.compactShell.zoomIn"_tr();
    if (drawSegment(
            "##preview-zoom-in",
            "+",
            curX,
            plusW,
            allowInput && zoomModel.zoom() < (core::ui::CompactTimelineZoomModel::kMaxZoom - 1e-4f),
            IM_COL32(0xdc, 0xe3, 0xee, 0xff),
            IM_COL32(0, 0, 0, 0),
            zoomInTip.c_str()
        )) {
        zoomModel.zoomIn(static_cast<float>(currentTick), totalTicksF);
    }
}

void drawReadOnlyPreviewTrack(
    EditorFrameContext const& ctx,
    float                     x,
    float                     y,
    float                     w,
    float                     h,
    int                       centerTick,
    int                       totalTicks,
    float                     s
) {
    ImGui::SetNextWindowPos({x, y});
    ImGui::SetNextWindowSize({w, h});
    ImGuiWindowFlags const flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                                 | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings
                                 | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs
                                 | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("##CompactTickPreviewTrack", nullptr, flags);

    ImVec2 const minPos = ImGui::GetWindowPos();
    ImVec2 const maxPos{minPos.x + w, minPos.y + h};
    ImDrawList*  dl       = ImGui::GetWindowDrawList();
    float const  rounding = 18.0f * s;

    drawSurfaceCard(dl, minPos, maxPos, rounding, kSheetBg, theme::kGlassBorder);

    float const  padX = 14.0f * s;
    float const  padY = 12.0f * s;
    ImVec2 const wellMin{minPos.x + padX, minPos.y + padY};
    ImVec2 const wellMax{maxPos.x - padX, maxPos.y - padY};
    float const  wellW     = std::max(1.0f, wellMax.x - wellMin.x);
    float const  centerX   = (wellMin.x + wellMax.x) * 0.5f;
    float const  pxPerTick = wellW / 800.0f; // +/- 400 ticks around preview tick

    dl->AddRectFilled(wellMin, wellMax, kTrackWellBg, 10.0f * s);
    dl->PushClipRect(wellMin, wellMax, true);

    float const zeroX = centerX + static_cast<float>(0 - centerTick) * pxPerTick;
    float const endX  = centerX + static_cast<float>(totalTicks - centerTick) * pxPerTick;
    if (zeroX > wellMin.x) {
        dl->AddRectFilled(wellMin, {std::min(zeroX, wellMax.x), wellMax.y}, IM_COL32(0, 0, 0, 88));
    }
    if (endX < wellMax.x) {
        dl->AddRectFilled({std::max(endX, wellMin.x), wellMin.y}, wellMax, IM_COL32(0, 0, 0, 88));
    }

    // Export range band.
    if (ctx.ui.exportUi.startTick && ctx.ui.exportUi.endTick) {
        int const   sTick = std::min(*ctx.ui.exportUi.startTick, *ctx.ui.exportUi.endTick);
        int const   eTick = std::max(*ctx.ui.exportUi.startTick, *ctx.ui.exportUi.endTick);
        float const ex0   = std::max(wellMin.x, centerX + static_cast<float>(sTick - centerTick) * pxPerTick);
        float const ex1   = std::min(wellMax.x, centerX + static_cast<float>(eTick - centerTick) * pxPerTick);
        if (ex1 > ex0) {
            dl->AddRectFilled({ex0, wellMin.y}, {ex1, wellMin.y + 4.0f * s}, kExportGold);
        }
    }

    // Ruler ticks without duplicate center tick text.
    float const rulerH = 20.0f * s;
    constexpr int64_t step   = 20;
    static_assert(step > 0);
    int64_t const minVis = std::max<int64_t>(0, int64_t{centerTick} - 400);
    int64_t const maxVis = std::min<int64_t>(totalTicks, int64_t{centerTick} + 400);
    int64_t const firstT = (minVis / step) * step;
    for (int64_t t = firstT; t <= maxVis; t += step) {
        float const tx    = centerX + static_cast<float>(t - centerTick) * pxPerTick;
        bool const  major = (t % 100) == 0;
        dl->AddLine(
            {tx, wellMin.y + (major ? 3.0f : 10.0f) * s},
            {tx, wellMin.y + rulerH},
            major ? IM_COL32(255, 255, 255, 72) : IM_COL32(255, 255, 255, 28),
            1.0f
        );
    }

    float const laneTop  = wellMin.y + rulerH + 6.0f * s;
    float const laneBot  = wellMax.y - 8.0f * s;
    float const laneMidY = (laneTop + laneBot) * 0.5f;

    if (auto const& project = ctx.state.project) {
        for (auto const& cam : project->cameras) {
            if (!cam.enabled) continue;
            for (auto const& clip : cam.clips) {
                float const x0 = centerX + static_cast<float>(clip.inTick - centerTick) * pxPerTick;
                float const x1 = centerX + static_cast<float>(clip.outTick - centerTick) * pxPerTick;
                if (x1 < wellMin.x || x0 > wellMax.x) continue;
                ImU32 const fill =
                    clip.exportEnabled ? theme::withAlpha(theme::kAccent, 0x48) : IM_COL32(0x4b, 0x55, 0x63, 0x36);
                dl->AddRectFilled({x0, laneTop}, {x1, laneBot}, fill, 6.0f * s);
                dl->AddRect({x0, laneTop}, {x1, laneBot}, IM_COL32(255, 255, 255, 40), 6.0f * s);
            }
        }

        for (auto const& marker : project->markers) {
            float const mx = centerX + static_cast<float>(marker.tick - centerTick) * pxPerTick;
            if (mx < wellMin.x || mx > wellMax.x) continue;
            dl->AddLine({mx, wellMin.y + rulerH}, {mx, laneBot}, theme::withAlpha(theme::kSuccess, 0x99), 1.5f);
        }

        float const dR          = 5.5f * s;
        auto        drawDiamond = [&](float kx, float ky, ImU32 fill) {
            if (kx < wellMin.x - dR || kx > wellMax.x + dR) return;
            ImVec2 const pts[4]{
                {kx,      ky - dR},
                {kx + dR, ky     },
                {kx,      ky + dR},
                {kx - dR, ky     },
            };
            dl->AddConvexPolyFilled(pts, 4, fill);
            dl->AddPolyline(pts, 4, theme::kKeyframeOutline, ImDrawFlags_Closed, 1.2f);
        };

        for (auto const& cam : project->cameras) {
            if (!cam.enabled) continue;
            for (auto const& [tick, kf] : cam.keysByTick) {
                (void)kf;
                drawDiamond(
                    centerX + static_cast<float>(tick - centerTick) * pxPerTick,
                    laneMidY,
                    IM_COL32(0xf4, 0xf7, 0xff, 0xf0)
                );
            }
        }
        float const fxY = laneBot - 12.0f * s;
        if (project->speedTrack.enabled) {
            for (auto const& [tick, kf] : project->speedTrack.keysByTick) {
                (void)kf;
                drawDiamond(centerX + static_cast<float>(tick - centerTick) * pxPerTick, fxY, theme::kSpeedFast);
            }
        }
        if (project->freezeTrack.enabled) {
            for (auto const& [tick, kf] : project->freezeTrack.keysByTick) {
                (void)kf;
                drawDiamond(centerX + static_cast<float>(tick - centerTick) * pxPerTick, fxY, theme::kFreezeAccent);
            }
        }
        if (project->timelapseTrack.enabled) {
            for (auto const& [tick, kf] : project->timelapseTrack.keysByTick) {
                (void)kf;
                drawDiamond(centerX + static_cast<float>(tick - centerTick) * pxPerTick, fxY, theme::kTimelapseAccent);
            }
        }
        if (project->timeOfDayTrack.enabled) {
            for (auto const& [tick, kf] : project->timeOfDayTrack.keysByTick) {
                (void)kf;
                drawDiamond(centerX + static_cast<float>(tick - centerTick) * pxPerTick, fxY, theme::kTimeOfDayAccent);
            }
        }
        if (project->weatherTrack.enabled) {
            for (auto const& [tick, kf] : project->weatherTrack.keysByTick) {
                (void)kf;
                drawDiamond(centerX + static_cast<float>(tick - centerTick) * pxPerTick, fxY, theme::kSpeedSlow);
            }
        }
    }

    // Centered white playhead indicator.
    dl->AddLine({centerX, wellMin.y + 2.0f}, {centerX, wellMax.y - 2.0f}, kPlayheadWhite, 2.0f * s);
    dl->AddTriangleFilled(
        {centerX - 5.0f * s, wellMin.y + 2.0f},
        {centerX + 5.0f * s, wellMin.y + 2.0f},
        {centerX, wellMin.y + 9.0f * s},
        kPlayheadWhite
    );

    dl->PopClipRect();
    ImGui::End();
}

} // namespace

void CompactTouchShell::draw(EditorShellPanels& panels, EditorFrameContext const& ctx) {
    ImGuiIO const& io          = ImGui::GetIO();
    ImVec2 const   displaySize = io.DisplaySize;
    if (displaySize.x <= 1.0f || displaySize.y <= 1.0f) return;

    float const displayW = displaySize.x;
    float const displayH = displaySize.y;

    core::ui::DisplayMetrics dm = ctx.displayMetrics;
    if (dm.framebufferWidth <= 0.0f || dm.framebufferHeight <= 0.0f) {
        dm.framebufferWidth  = displayW;
        dm.framebufferHeight = displayH;
    }
    core::ui::RectF safeRect =
        ctx.layoutSolution.safeRect.empty() ? core::ui::computeSafeRect(dm) : ctx.layoutSolution.safeRect;
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displayW, displayH};
    }
    float const s = editor::ui::resolveCompactShellScale(ctx.uiMetrics.scale, safeRect.w, safeRect.h);

    // Redirect selection requests before computing input gates for the underlying timeline.
    bool const popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    if (ctx.ui.inspectorDrawerOpen) {
        if (!popupOpen && ctx.ui.activeModal == state::editor::EditorModal::None
            && ctx.ui.inspectorPage == state::editor::InspectorPage::Selection
            && status_bar::countSelection(ctx.selection).keyframes > 0) {
            mMenuModal.openKeyframeInspector(ctx);
        } else {
            ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
        }
    }

    bool const modalOpen     = ctx.ui.activeModal != state::editor::EditorModal::None;
    bool const tickInputOpen = ctx.ui.tickInput.open;
    bool const exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);
    bool const previewActive = !ctx.state.paused && ctx.ui.autoPreviewEnabled && !ctx.state.previewFreeView
                            && ctx.state.timelinePreviewActive && !modalOpen && !tickInputOpen
                            && !popupOpen && !ImGui::GetIO().WantTextInput && !exportActive
                            && !playback::ui::traits().hasDesktopWindow;
    // The root owns pause submission. Keep the returning controls inert through the initiating swipe.
    if (!previewActive || mPendingPreviewPause != &ctx.vm) {
        mPendingPreviewPause = nullptr;
    }
    uint64_t const touchSeq     = input::gameTouchDownSeq();
    bool const     touchActive  = input::isGameTouchActive();
    bool const     newGameTouch = mTouchSeqInitialized ? touchSeq != mLastGameTouchDownSeq : touchActive;
    mTouchSeqInitialized        = true;
    mLastGameTouchDownSeq       = touchSeq;
    if (newGameTouch && previewActive) {
        mPendingPreviewPause     = &ctx.vm;
        mPreviewTakeoverNoInputs = true;
    }
    if (!touchActive) mPreviewTakeoverNoInputs = false;
    bool const previewPausePending = mPendingPreviewPause == &ctx.vm;
    bool const previewHidingChrome = previewActive && !previewPausePending;

    // 1. Background full-bleed viewport.
    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(displaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGuiWindowFlags viewportFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                   | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar
                                   | ImGuiWindowFlags_NoScrollWithMouse;
    if (previewHidingChrome || mPreviewTakeoverNoInputs) viewportFlags |= ImGuiWindowFlags_NoInputs;
    if (panels.viewport.gameTexture() == ImTextureID{}) {
        viewportFlags |= ImGuiWindowFlags_NoBackground;
    }
    if (ImGui::Begin("##CompactViewport", nullptr, viewportFlags)) {
        panels.viewport.draw(ctx, /*maximized=*/false);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);

    // 2. Mutual exclusivity.
    if (ctx.ui.compactTimelineExpanded != mPrevTimelineExpanded) {
        mMultiTrackOpen = ctx.ui.compactTimelineExpanded;
    }

    bool const timelineHidden = ctx.ui.compactTimelineHidden;

    if (previewHidingChrome || timelineHidden) {
        mMultiTrackOpen           = false;
        mDraggingMultiTrackHandle = false;
        mScrubbingOverview        = false;
    }
    if (modalOpen || tickInputOpen || previewHidingChrome || timelineHidden) {
        mStepRepeat              = {};
        mScrubbingSlider         = false;
        mPanningPreviewScrollbar = false;
        mPreviewDockInteracting  = false;
    }

    bool escapeConsumed = false;
    if (!popupOpen && !modalOpen && !tickInputOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (mMultiTrackOpen) {
            mMultiTrackOpen = false;
            escapeConsumed  = true;
        }
    }

    ImGuiWindowFlags const overlayFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing
        | (mPreviewTakeoverNoInputs ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    int const totalTicks  = std::max(1, ctx.state.totalTicks);
    int const currentTick = std::clamp(panels.timeline.displayTick(ctx), 0, totalTicks);
    bool      repeatUsed  = false;

    if (ctx.ui.lastTimelineIntent.seq != mLastZoomIntentSeq) {
        mLastZoomIntentSeq = ctx.ui.lastTimelineIntent.seq;
        switch (ctx.ui.lastTimelineIntent.kind) {
        case state::editor::TimelineIntent::Kind::ZoomIn:
            mPreviewZoom.zoomIn(static_cast<float>(currentTick), static_cast<float>(totalTicks));
            break;
        case state::editor::TimelineIntent::Kind::ZoomOut:
            mPreviewZoom.zoomOut(static_cast<float>(currentTick), static_cast<float>(totalTicks));
            break;
        case state::editor::TimelineIntent::Kind::ResetZoom:
            mPreviewZoom.resetZoom();
            break;
        default:
            break;
        }
    }

    if (mLastObservedTick != currentTick) {
        if (mLastObservedTick >= 0) {
            mPreviewZoom.ensureTickVisible(static_cast<float>(currentTick), static_cast<float>(totalTicks));
        }
        mLastObservedTick = currentTick;
    }

    // 3. Keep the visibility toggle accessible when the timeline is manually hidden.
    if (!previewHidingChrome && !modalOpen && !tickInputOpen) {
        std::string const menuLabel = "playback.refactorEditor.compact.menuTitle"_tr();
        float const       pillX     = safeRect.x + 24.0f * s;
        float const       pillY     = safeRect.y + 18.0f * s;
        float const       pillH     = 56.0f * s;
        float const       btnH      = 44.0f * s;
        float const       btnY      = (pillH - btnH) * 0.5f;
        float const       padX      = 8.0f * s;
        float const       menuW     = std::max(86.0f * s, ImGui::CalcTextSize(menuLabel.c_str()).x + 42.0f * s);
        float const       actionW   = 44.0f * s;
        float const       gap       = 4.0f * s;
        float const       divGap    = 6.0f * s;
        float const       pillW     = padX + menuW + divGap * 4.0f + actionW * 4.0f + gap * 2.0f + btnY;

        ImGui::SetNextWindowPos({pillX, pillY});
        ImGui::SetNextWindowSize({pillW, pillH});
        ImGui::Begin("##CompactTopLeftPill", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(
            dl,
            winPos,
            {winPos.x + pillW, winPos.y + pillH},
            pillH * 0.5f,
            theme::kGlassBg,
            theme::kGlassBorder
        );

        float curX = padX;
        ImGui::SetCursorPos({curX, btnY});
        if (compactButton(
                "##tl-menu",
                menuLabel.c_str(),
                {menuW, btnH},
                {.style = ButtonStyle::Flat, .rounding = btnH * 0.5f, .icon = ICON_LIST},
                s
            )) {
            ctx.dispatch(state::editor::actions::OpenCompactMenu{});
        }
        curX += menuW + divGap;
        drawCapsuleDivider(dl, winPos.x + curX, winPos.y + pillH * 0.5f, pillH);
        curX += divGap;

        ImGui::SetCursorPos({curX, btnY});
        std::string const undoLabel = "playback.refactorEditor.compactShell.undo"_tr();
        if (compactButton(
                "##tl-undo",
                nullptr,
                {actionW, btnH},
                {.style   = ButtonStyle::Flat,
                 .enabled = ctx.state.canUndo && !exportActive,
                 .circle  = true,
                 .icon    = ICON_UNDO,
                 .tooltip = undoLabel.c_str()},
                s
            )) {
            ctx.dispatch(state::editor::actions::Undo{});
        }
        curX += actionW + gap;

        ImGui::SetCursorPos({curX, btnY});
        std::string const redoLabel = "playback.refactorEditor.compactShell.redo"_tr();
        if (compactButton(
                "##tl-redo",
                nullptr,
                {actionW, btnH},
                {.style   = ButtonStyle::Flat,
                 .enabled = ctx.state.canRedo && !exportActive,
                 .circle  = true,
                 .icon    = ICON_REDO,
                 .tooltip = redoLabel.c_str()},
                s
            )) {
            ctx.dispatch(state::editor::actions::Redo{});
        }
        curX += actionW + divGap;
        drawCapsuleDivider(dl, winPos.x + curX, winPos.y + pillH * 0.5f, pillH);
        curX += divGap;

        ImGui::SetCursorPos({curX, btnY});
        if (drawTimelineVisibilityButton(timelineHidden, actionW, s)) {
            ctx.dispatch(state::editor::actions::ToggleCompactTimelineHidden{});
        }
        curX += actionW + gap;

        ImGui::SetCursorPos({curX, btnY});
        if (compactButton(
                "##tl-hide-ui",
                nullptr,
                {actionW, btnH},
                {.style   = ButtonStyle::Flat,
                 .enabled = !exportActive,
                 .circle  = true,
                 .icon    = ICON_HIDE,
                 .tooltip = "Hide UI"},
                s
            )) {
            ctx.submitAction({state::EditorActionType::ToggleEditorUi});
        }
        ImGui::End();
    }

    // Shared first-person hotbar clearance for the reset-orbit pill and the centered bottom dock.
    // Multi-track sheet stays flush to the bottom (native HUD is hidden while it is open).
    float const dockH           = 112.0f * s;
    float const hotbarClearance = 96.0f * s;
    float const dockBottomLimit = std::min(displayH - hotbarClearance, safeRect.bottom() - 84.0f * s);
    float const dockY = std::clamp(dockBottomLimit - dockH, safeRect.y + 96.0f * s, displayH - 14.0f * s - dockH);

    // 4. Follow-mode Reset Orbit & perspective toggle pills (placed safely above bottom bar / multi-track sheet).
    if (!previewHidingChrome && !modalOpen && !tickInputOpen && !exportActive) {
        float const pillH = 44.0f * s;
        float const bottomTop =
            mMultiTrackOpen ? (displayH - 20.0f * s - 364.0f * s) : (timelineHidden ? (displayH - 14.0f * s) : dockY);
        float const pillY  = std::max(safeRect.y + 110.0f * s, bottomTop - 12.0f * s - pillH);
        float       rightX = safeRect.right() - 24.0f * s;

        if (ctx.state.followingRecordedPlayer && ctx.state.followThirdPerson) {
            std::string const resetLabel = "playback.refactorEditor.compactShell.resetOrbit"_tr();
            float const       pillW      = std::max(110.0f * s, ImGui::CalcTextSize(resetLabel.c_str()).x + 44.0f * s);
            float const       pillX      = rightX - pillW;

            ImGui::SetNextWindowPos({pillX, pillY});
            ImGui::SetNextWindowSize({pillW, pillH});
            ImGui::Begin("##CompactResetOrbitPill", nullptr, overlayFlags);
            ImVec2 const winPos = ImGui::GetWindowPos();
            drawSurfaceCard(
                ImGui::GetWindowDrawList(),
                winPos,
                {winPos.x + pillW, winPos.y + pillH},
                pillH * 0.5f,
                theme::kGlassBg,
                theme::kGlassBorder
            );
            ImGui::SetCursorPos({0.0f, 0.0f});
            if (compactButton(
                    "##reset-orbit",
                    resetLabel.c_str(),
                    {pillW, pillH},
                    {.style = ButtonStyle::Flat, .rounding = pillH * 0.5f, .icon = ICON_RESET},
                    s
                )) {
                ctx.dispatch(state::editor::actions::ResetThirdPersonOrbit{});
            }
            ImGui::End();
            rightX = pillX - 8.0f * s;
        }

        // Perspective toggle pill: 1P / 3P when following, Free / Free · 3P in free-cam.
        bool const        following = ctx.state.followingRecordedPlayer;
        std::string const perspLabel =
            following ? (ctx.state.followThirdPerson ? "playback.refactorEditor.compactShell.cameraFollow3p"_tr()
                                                     : "playback.refactorEditor.compactShell.cameraFollow1p"_tr())
                      : (ctx.state.allowFreeCamThirdPerson
                             ? ("playback.refactorEditor.compactShell.cameraFree"_tr() + " · "
                                + "playback.refactorEditor.compactShell.cameraFollow3p"_tr())
                             : "playback.refactorEditor.compactShell.cameraFree"_tr());
        char const* const perspIcon = following ? (ctx.state.followThirdPerson ? ICON_USER : ICON_EYE)
                                                : (ctx.state.allowFreeCamThirdPerson ? ICON_USER : ICON_CAMERA);
        bool const        perspActive = following ? ctx.state.followThirdPerson : ctx.state.allowFreeCamThirdPerson;
        float const       perspW      = std::max(84.0f * s, ImGui::CalcTextSize(perspLabel.c_str()).x + 44.0f * s);
        float const       perspX      = rightX - perspW;

        ImGui::SetNextWindowPos({perspX, pillY});
        ImGui::SetNextWindowSize({perspW, pillH});
        ImGui::Begin("##CompactPerspectivePill", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        drawSurfaceCard(
            ImGui::GetWindowDrawList(),
            winPos,
            {winPos.x + perspW, winPos.y + pillH},
            pillH * 0.5f,
            theme::kGlassBg,
            theme::kGlassBorder
        );
        ImGui::SetCursorPos({0.0f, 0.0f});
        if (compactButton(
                "##perspective-toggle",
                perspLabel.c_str(),
                {perspW, pillH},
                {.style = ButtonStyle::Flat, .active = perspActive, .rounding = pillH * 0.5f, .icon = perspIcon},
                s
            )) {
            if (following) {
                state::EditorAction action{state::EditorActionType::SetFollowThirdPerson};
                action.value = !ctx.state.followThirdPerson;
                ctx.submitAction(std::move(action));
            } else {
                state::EditorAction action{state::EditorActionType::SetAllowFreeCamThirdPerson};
                action.value = !ctx.state.allowFreeCamThirdPerson;
                ctx.submitAction(std::move(action));
            }
        }
        ImGui::End();
    }

    // 5. Centered two-row bottom dock.
    if (!previewHidingChrome && !timelineHidden && !mMultiTrackOpen && !modalOpen && !tickInputOpen) {
        // The centered transport needs 230 units plus 122 per side for actions, padding and a gap.
        float const dockW = playback::ui::traits().hasDesktopWindow
                              ? std::min(648.0f * s, std::max(460.0f * s, displayW - 48.0f * s))
                              : std::clamp(displayW - 360.0f * s, 474.0f * s, 648.0f * s);
        float const row1H = 54.0f * s;
        float const row2Y = row1H;
        float const row2H = 58.0f * s;
        float const dockX = std::round((displayW - dockW) * 0.5f);

        ImGui::SetNextWindowPos({dockX, dockY});
        ImGui::SetNextWindowSize({dockW, dockH});
        ImGui::Begin("##CompactBottomBar", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(
            dl,
            winPos,
            {winPos.x + dockW, winPos.y + dockH},
            22.0f * s,
            theme::kGlassBg,
            theme::kGlassBorder
        );
        dl->AddLine(
            {winPos.x + 14.0f * s, winPos.y + row1H},
            {winPos.x + dockW - 14.0f * s, winPos.y + row1H},
            theme::kGlassBorder,
            1.0f
        );

        bool dockActive = false;

        // Row 1: Zoomable timeline well + right zoom capsule.
        float const padX      = 14.0f * s;
        float const zoomPillW = 104.0f * s;
        float const zoomPillH = 34.0f * s;
        float const row1Gap   = 10.0f * s;
        float const wellW     = std::max(120.0f * s, dockW - 2.0f * padX - zoomPillW - row1Gap);
        float const wellH     = 40.0f * s;
        float const wellY     = (row1H - wellH) * 0.5f;
        drawPreviewTimelineWell(
            panels,
            ctx,
            dl,
            {padX, wellY},
            wellW,
            wellH,
            currentTick,
            totalTicks,
            !popupOpen && !mPreviewTakeoverNoInputs,
            s,
            mPreviewZoom,
            mScrubbingSlider,
            mPanningPreviewScrollbar,
            mScrollbarDragOffsetNorm,
            mLastObservedTick,
            &dockActive
        );

        float const zoomPillX = padX + wellW + row1Gap;
        float const zoomPillY = (row1H - zoomPillH) * 0.5f;
        drawPreviewZoomPill(
            dl,
            {zoomPillX, zoomPillY},
            zoomPillW,
            zoomPillH,
            currentTick,
            totalTicks,
            !popupOpen,
            s,
            mPreviewZoom,
            &dockActive
        );

        // Row 2: Left tick chip | Center transport | Right icon-only action buttons.
        float const row2CenterY = row2Y + row2H * 0.5f;
        float const stepSide    = 44.0f * s;
        float const playD       = 46.0f * s;
        float const tGap        = 2.0f * s;
        float const transportW  = 4.0f * stepSide + playD + 4.0f * tGap;
        float const transportX  = std::round((dockW - transportW) * 0.5f);
        float const transportY  = row2Y + (row2H - playD) * 0.5f;

        std::string const tickLabel    = "playback.refactorEditor.transport.tickUnit"_tr(currentTick);
        float const       textW        = ImGui::CalcTextSize(tickLabel.c_str()).x;
        float const       desiredTickW = std::clamp(textW + 42.0f * s, 108.0f * s, 134.0f * s);
        float const       tickChipW    = std::min(desiredTickW, std::max(72.0f * s, transportX - padX - 8.0f * s));
        float const       tickChipH    = 40.0f * s;
        float const       tickChipY    = row2Y + (row2H - tickChipH) * 0.5f;

        ImGui::SetCursorPos({padX, tickChipY});
        drawTickChip(ctx, tickChipW, tickChipH, 20.0f * s, currentTick, totalTicks, s, !popupOpen);
        if (ImGui::IsItemActive()) {
            dockActive = true;
        }

        float const leftEnd = padX + tickChipW;
        if ((transportX - leftEnd) >= 12.0f * s) {
            drawCapsuleDivider(dl, winPos.x + (leftEnd + transportX) * 0.5f, winPos.y + row2CenterY, 44.0f * s);
        }

        ImGui::SetCursorPos({transportX, transportY});
        drawTransportCluster(
            panels,
            ctx,
            s,
            stepSide,
            playD,
            tGap,
            totalTicks,
            !popupOpen,
            repeatUsed,
            mStepRepeat,
            previewPausePending,
            &dockActive
        );

        float const rightBtnSide = 44.0f * s;
        float const rightBtnGap  = 12.0f * s;
        float const rightBtnY    = row2Y + (row2H - rightBtnSide) * 0.5f;
        float const multiBtnX    = dockW - padX - rightBtnSide;
        float const kfBtnX       = multiBtnX - rightBtnGap - rightBtnSide;
        float const transportEnd = transportX + transportW;
        if ((kfBtnX - transportEnd) >= 12.0f * s) {
            drawCapsuleDivider(dl, winPos.x + (transportEnd + kfBtnX) * 0.5f, winPos.y + row2CenterY, 44.0f * s);
        }

        ImGui::SetCursorPos({kfBtnX, rightBtnY});
        drawPreviewKeyframeCircleButton(ctx, rightBtnSide, currentTick, exportActive, !popupOpen, s, &dockActive);

        ImGui::SetCursorPos({multiBtnX, rightBtnY});
        std::string const multiTip = "playback.refactorEditor.compact.multitrack"_tr();
        if (compactButton(
                "##compact-multitrack-btn",
                nullptr,
                {rightBtnSide, rightBtnSide},
                {.style      = ButtonStyle::GlassChip,
                 .enabled    = !popupOpen,
                 .circle     = true,
                 .vectorIcon = widgets::VectorIcon::MultiTrack,
                 .tooltip    = multiTip.c_str()},
                s
            )) {
            mMultiTrackOpen = true;
            ctx.dispatch(state::editor::actions::SetCompactTimelineExpanded{true});
        }
        if (ImGui::IsItemActive()) {
            dockActive = true;
        }

        mPreviewDockInteracting = mScrubbingSlider || mPanningPreviewScrollbar || dockActive;
        ImGui::End();
    } else {
        mPreviewDockInteracting = false;
    }

    // 6. Full-width focused multi-track sheet (mMultiTrackOpen && !modalOpen && !tickInputOpen).
    if (mMultiTrackOpen && !modalOpen && !tickInputOpen) {
        float const sheetX = 24.0f * s;
        float const sheetW = std::max(320.0f * s, displayW - 48.0f * s);
        float const sheetH = 360.0f * s;
        float const sheetY = displayH - 20.0f * s - sheetH;

        ImGui::SetNextWindowPos({sheetX, sheetY});
        ImGui::SetNextWindowSize({sheetW, sheetH});
        ImGui::Begin("##CompactMultiTrackSheet", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(dl, winPos, {winPos.x + sheetW, winPos.y + sheetH}, 20.0f * s, kSheetBg, theme::kGlassBorder);

        // Top-center drag handle (72x6*s) to collapse downward.
        float const handleBandH = 20.0f * s;
        float const handleW     = 72.0f * s;
        float const handleH     = 5.0f * s;
        ImGui::SetCursorPos({(sheetW - handleW * 2.0f) * 0.5f, 0.0f});
        ImGui::InvisibleButton("##multitrack-handle", {handleW * 2.0f, handleBandH});
        if (ImGui::IsItemActivated()) {
            mDraggingMultiTrackHandle = true;
            mMultiTrackHandleStartY   = io.MousePos.y;
        }
        if (mDraggingMultiTrackHandle) {
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if ((io.MousePos.y - mMultiTrackHandleStartY) > 36.0f * s) {
                    mDraggingMultiTrackHandle = false;
                    mMultiTrackOpen           = false;
                }
            } else {
                mDraggingMultiTrackHandle = false;
            }
        }
        float const hx = winPos.x + (sheetW - handleW) * 0.5f;
        float const hy = winPos.y + (handleBandH - handleH) * 0.5f;
        dl->AddRectFilled({hx, hy}, {hx + handleW, hy + handleH}, IM_COL32(255, 255, 255, 110), handleH * 0.5f);

        // Top row (54*s).
        float const padX       = 12.0f * s;
        float const gap        = 6.0f * s;
        float const divGap     = 6.0f * s;
        float const topRowY    = handleBandH;
        float const topRowH    = 54.0f * s;
        float const topBtnH    = 44.0f * s;
        float const topBtnY    = topRowY + (topRowH - topBtnH) * 0.5f;
        float const topRound   = 12.0f * s;
        bool const  hasProject = ctx.state.project != nullptr;

        std::string activeSceneName = "Scene";
        if (hasProject) {
            for (auto const& sc : ctx.state.project->scenes) {
                if (sc.id == ctx.state.project->activeSceneId) {
                    activeSceneName = sc.name;
                    break;
                }
            }
        }
        std::string const sceneBtnLabel = activeSceneName + " " ICON_CHEVRON_DOWN;
        float const       sceneW =
            std::clamp(ImGui::CalcTextSize(sceneBtnLabel.c_str()).x + 28.0f * s, 92.0f * s, 160.0f * s);
        ImVec2 sceneMin{};
        ImVec2 sceneMax{};
        ImGui::SetCursorPos({padX, topBtnY});
        sceneMin = ImGui::GetCursorScreenPos();
        sceneMax = {sceneMin.x + sceneW, sceneMin.y + topBtnH};
        if (compactButton(
                "##mt-scene-btn",
                sceneBtnLabel.c_str(),
                {sceneW, topBtnH},
                {.style = ButtonStyle::GlassChip, .enabled = hasProject && !exportActive, .rounding = topRound},
                s
            )) {
            widgets::openAnchoredPopup("##compact-scene-menu", sceneMin, sceneMax);
        }

        std::string const addTrackLabel = "playback.refactorEditor.compactShell.addTrack"_tr();
        float const       addTrackX     = padX + sceneW + gap;
        float const       addTrackW     = std::max(98.0f * s, ImGui::CalcTextSize(addTrackLabel.c_str()).x + 44.0f * s);
        ImGui::SetCursorPos({addTrackX, topBtnY});
        ImVec2 const trackMin = ImGui::GetCursorScreenPos();
        ImVec2 const trackMax{trackMin.x + addTrackW, trackMin.y + topBtnH};
        if (compactButton(
                "##mt-add-track-btn",
                addTrackLabel.c_str(),
                {addTrackW, topBtnH},
                {.style    = ButtonStyle::GlassChip,
                 .enabled  = hasProject && !exportActive,
                 .rounding = topRound,
                 .icon     = ICON_ADD},
                s
            )) {
            widgets::openAnchoredPopup("##compact-add-track-menu", trackMin, trackMax);
        }

        float const mtTickX = addTrackX + addTrackW + gap;
        float const mtTickW = 128.0f * s;
        ImGui::SetCursorPos({mtTickX, topBtnY});
        drawTickChip(ctx, mtTickW, topBtnH, topRound, currentTick, totalTicks, s, !popupOpen);

        // Right-aligned top row actions (drawn right-to-left): [Add Key] [Split] [Marker] | [Collapse].
        auto const iconButtonWidth = [s](std::string const& label, float minWidth) {
            return std::max(minWidth * s, ImGui::CalcTextSize(label.c_str()).x + 44.0f * s);
        };
        auto const        kfState = resolveKeyframeAction(ctx, currentTick, exportActive);
        std::string const kfLabel = kfState.canUpdateAtTick ? "playback.refactorEditor.compact.updateKeyframe"_tr()
                                                            : "playback.refactorEditor.compactShell.keyframeShort"_tr();
        std::string const collapseLabel = "playback.refactorEditor.compact.collapse"_tr();
        std::string const markerLabel   = "playback.refactorEditor.compactShell.addMarker"_tr();
        std::string const splitLabel    = "playback.refactorEditor.compactShell.splitShort"_tr();
        float const       collapseW     = iconButtonWidth(collapseLabel, 86.0f);
        float const       kfW           = iconButtonWidth(kfLabel, 144.0f);
        float const       markerW       = iconButtonWidth(markerLabel, 82.0f);
        float const       splitW        = iconButtonWidth(splitLabel, 82.0f);
        float             rx            = sheetW - padX - collapseW;

        ImGui::SetCursorPos({rx, topBtnY});
        if (compactButton(
                "##mt-collapse",
                collapseLabel.c_str(),
                {collapseW, topBtnH},
                {.style = ButtonStyle::Flat, .rounding = topRound, .icon = ICON_CHEVRON_DOWN},
                s
            )) {
            mMultiTrackOpen = false;
        }

        rx -= divGap;
        drawCapsuleDivider(dl, winPos.x + rx, winPos.y + topRowY + topRowH * 0.5f, topRowH);
        rx -= (divGap + markerW);
        ImGui::SetCursorPos({rx, topBtnY});
        if (compactButton(
                "##mt-marker",
                markerLabel.c_str(),
                {markerW, topBtnH},
                {.style    = ButtonStyle::Flat,
                 .enabled  = hasProject && !exportActive,
                 .rounding = topRound,
                 .icon     = ICON_ADD_MARKER},
                s
            )) {
            ctx.dispatch(state::editor::actions::AddMarkerAtPlayhead{});
        }

        rx -= (splitW + gap);
        ImGui::SetCursorPos({rx, topBtnY});
        bool const canSplit = hasProject && !exportActive && ctx.ui.timelineCapabilities.canSplitClipAtPlayhead;
        if (compactButton(
                "##mt-split",
                splitLabel.c_str(),
                {splitW, topBtnH},
                {.style = ButtonStyle::Flat, .enabled = canSplit, .rounding = topRound, .icon = ICON_SPLIT},
                s
            )) {
            ctx.dispatch(state::editor::actions::SplitClipAtPlayhead{});
        }

        rx -= (kfW + gap);
        ImGui::SetCursorPos({rx, topBtnY});
        drawKeyframeActionButton(ctx, kfState, kfLabel, kfW, topBtnH, topRound, currentTick, exportActive, s);

        // Middle tracks area.
        float const bottomRowH = 60.0f * s;
        float const bottomPadY = 8.0f * s;
        float const tracksY    = topRowY + topRowH + 4.0f * s;
        float const tracksH    = std::max(80.0f * s, sheetH - tracksY - bottomRowH - bottomPadY * 2.0f);
        ImGui::SetCursorPos({padX, tracksY});
        ImGui::BeginChild(
            "##CompactMultiTrackBody",
            {sheetW - padX * 2.0f, tracksH},
            false,
            ImGuiWindowFlags_NoScrollbar
        );
        panels.timeline.draw(
            ctx,
            !popupOpen && !mPreviewTakeoverNoInputs,
            TimelinePanel::DisplayOptions{.compactSheetMode = true, .hideTopToolbar = true, .hideToolStrip = true}
        );
        ImGui::EndChild();

        // Bottom row (60*s): Left 5-button transport + Right overview bar (click cycles 1x/2x/4x, drag seeks).
        float const botY       = sheetH - bottomPadY - bottomRowH;
        float const stepSide   = 44.0f * s;
        float const playD      = 48.0f * s;
        float const tGap       = 4.0f * s;
        float const transportW = 4.0f * stepSide + playD + 4.0f * tGap;
        ImGui::SetCursorPos({padX, botY + (bottomRowH - playD) * 0.5f});
        drawTransportCluster(
            panels, ctx, s, stepSide, playD, tGap, totalTicks, !popupOpen, repeatUsed, mStepRepeat, previewPausePending
        );

        float const ovX = padX + transportW + gap * 2.0f;
        float const ovW = std::max(80.0f * s, sheetW - padX - ovX);
        ImGui::SetCursorPos({ovX, botY});
        ImGui::InvisibleButton("##mt-overview-bar", {ovW, bottomRowH});
        bool const ovActive = !popupOpen && ImGui::IsItemActive();

        ImVec2 const ovMin{winPos.x + ovX, winPos.y + botY + 10.0f * s};
        ImVec2 const ovMax{winPos.x + ovX + ovW, winPos.y + botY + bottomRowH - 10.0f * s};
        dl->AddRectFilled(ovMin, ovMax, kTrackWellBg, 14.0f * s);
        dl->AddRect(ovMin, ovMax, theme::kGlassBorder, 14.0f * s);

        if (ImGui::IsItemActivated()) {
            mScrubbingOverview  = true;
            mOverviewDragStartX = io.MousePos.x;
            mOverviewDragged    = false;
        }
        if (mScrubbingOverview) {
            if (ovActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (std::abs(io.MousePos.x - mOverviewDragStartX) > 4.0f * s) {
                    mOverviewDragged = true;
                }
                if (mOverviewDragged) {
                    float const norm = std::clamp((io.MousePos.x - ovMin.x) / std::max(1.0f, ovW), 0.0f, 1.0f);
                    auto const  tick = std::llround(norm * static_cast<double>(totalTicks));
                    int const   seek = static_cast<int>(std::clamp<int64_t>(tick, 0, totalTicks));
                    panels.timeline.seekTo(ctx, seek);
                }
            } else {
                if (!mOverviewDragged) {
                    mOverviewZoomTier = (mOverviewZoomTier == 1) ? 2 : (mOverviewZoomTier == 2) ? 4 : 1;
                    panels.timeline.resetZoom();
                    if (mOverviewZoomTier >= 2) panels.timeline.zoomIn();
                    if (mOverviewZoomTier >= 4) panels.timeline.zoomIn();
                }
                mScrubbingOverview = false;
            }
        }

        if (ctx.ui.exportUi.startTick && ctx.ui.exportUi.endTick) {
            int const   sTick = std::clamp(*ctx.ui.exportUi.startTick, 0, totalTicks);
            int const   eTick = std::clamp(*ctx.ui.exportUi.endTick, 0, totalTicks);
            float const ex0 =
                ovMin.x + ovW * (static_cast<float>(std::min(sTick, eTick)) / static_cast<float>(totalTicks));
            float const ex1 =
                ovMin.x + ovW * (static_cast<float>(std::max(sTick, eTick)) / static_cast<float>(totalTicks));
            dl->AddRectFilled(
                {ex0, ovMin.y + 4.0f * s},
                {std::max(ex0 + 2.0f, ex1), ovMax.y - 4.0f * s},
                kExportGold,
                4.0f * s
            );
        }
        float const ovCurX = ovMin.x + ovW * (static_cast<float>(currentTick) / static_cast<float>(totalTicks));
        dl->AddLine({ovCurX, ovMin.y + 2.0f}, {ovCurX, ovMax.y - 2.0f}, kPlayheadWhite, 2.0f * s);

        char zoomTag[16]{};
        std::snprintf(zoomTag, sizeof(zoomTag), "%dx", mOverviewZoomTier);
        ImVec2 const zSz = ImGui::CalcTextSize(zoomTag);
        dl->AddText({ovMax.x - zSz.x - 10.0f * s, (ovMin.y + ovMax.y - zSz.y) * 0.5f}, theme::kTextDim, zoomTag);

        // Scene & Add-Track popups.
        if (widgets::beginAnchoredPopup("##compact-scene-menu")) {
            if (hasProject) {
                for (auto const& sc : ctx.state.project->scenes) {
                    bool const active = (sc.id == ctx.state.project->activeSceneId);
                    if (ImGui::MenuItem(sc.name.c_str(), nullptr, active)) {
                        state::EditorAction act{state::EditorActionType::SwitchScene};
                        act.id = sc.id;
                        ctx.submitAction(std::move(act));
                    }
                }
                ImGui::Separator();
                if (ImGui::MenuItem("playback.refactorEditor.timeline.addScene"_tr().c_str())) {
                    ctx.submitAction({state::EditorActionType::AddScene});
                }
            }
            widgets::endAnchoredPopup();
        }
        if (widgets::beginAnchoredPopup("##compact-add-track-menu")) {
            if (ImGui::MenuItem(("playback.refactorEditor.timeline.addCameraTrack"_tr()).c_str())) {
                ctx.submitAction({state::EditorActionType::AddFreeCamera});
            }
            bool const hasSpeed = hasProject && ctx.state.project->speedTrack.isVisible();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addSpeedTrack"_tr().c_str(),
                    nullptr,
                    hasSpeed,
                    !hasSpeed
                )) {
                ctx.submitAction({state::EditorActionType::AddSpeedTrack});
            }
            bool const hasFreeze = hasProject && ctx.state.project->freezeTrack.isVisible();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addFreezeTrack"_tr().c_str(),
                    nullptr,
                    hasFreeze,
                    !hasFreeze
                )) {
                ctx.submitAction({state::EditorActionType::AddFreezeTrack});
            }
            bool const hasTimelapse = hasProject && ctx.state.project->timelapseTrack.isVisible();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addTimelapseTrack"_tr().c_str(),
                    nullptr,
                    hasTimelapse,
                    !hasTimelapse
                )) {
                ctx.submitAction({state::EditorActionType::AddTimelapseTrack});
            }
            bool const hasTod = hasProject && ctx.state.project->timeOfDayTrack.isVisible();
            if (ImGui::MenuItem("playback.refactorEditor.timeOfDay.addTrack"_tr().c_str(), nullptr, hasTod, !hasTod)) {
                ctx.submitAction({state::EditorActionType::AddTimeOfDayTrack});
            }
            bool const hasWeather = hasProject && ctx.state.project->weatherTrack.isVisible();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.weather.addTrack"_tr().c_str(),
                    nullptr,
                    hasWeather,
                    !hasWeather
                )) {
                ctx.submitAction({state::EditorActionType::AddWeatherTrack});
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.addAudioTrack"_tr().c_str())) {
                ctx.submitAction({state::EditorActionType::AddAudioTrack});
            }
            widgets::endAnchoredPopup();
        }

        ImGui::End();
    }

    if (!repeatUsed) {
        mStepRepeat = {};
    }

    // 7. Native tick input bar + read-only multi-track preview above barTop.
    if (tickInputOpen) {
        float const barTop     = mTickInputBar.draw(ctx, mSoftKeyboardHeightPx, &escapeConsumed);
        float const availAbove = barTop - safeRect.y - 30.0f * s;
        if (availAbove >= 56.0f * s) {
            float const previewH = std::min(180.0f * s, availAbove);
            float const previewY = std::max(safeRect.y + 18.0f * s, barTop - 12.0f * s - previewH);
            int const   draft    = std::clamp(ctx.ui.tickInput.draftTick, 0, totalTicks);
            drawReadOnlyPreviewTrack(
                ctx,
                24.0f * s,
                previewY,
                std::max(320.0f * s, displayW - 48.0f * s),
                previewH,
                draft,
                totalTicks,
                s
            );
        }
    }

    // 8. Centered single-layer menu modal.
    mMenuModal.draw(panels, ctx, &escapeConsumed);

    if (escapeConsumed) {
        widgets::consumeEscape();
    }

    ImGui::PopStyleVar(2);

    if (ctx.ui.compactTimelineExpanded != mMultiTrackOpen) {
        ctx.dispatch(state::editor::actions::SetCompactTimelineExpanded{mMultiTrackOpen});
    }
    mPrevTimelineExpanded = mMultiTrackOpen;
}

} // namespace playback::editor::ui
