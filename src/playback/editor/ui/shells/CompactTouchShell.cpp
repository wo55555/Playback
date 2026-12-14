#include "playback/editor/ui/shells/CompactTouchShell.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/TimelinePanel.h"
#include "playback/editor/ui/panels/ViewportPanel.h"
#include "playback/exporting/ExportTypes.h"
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
    bool const   hasLabel = (label != nullptr && *label != '\0');
    float const  vecBox   = std::min(size.y * 0.78f, std::max(28.0f * s, ImGui::GetFontSize() * 1.65f));
    float const  iconW =
        opts.vectorIcon.has_value() ? vecBox * 0.62f : (hasIcon ? std::max(14.0f * s, metrics::iconGlyph()) : 0.0f);
    float const  gap      = (hasIcon && hasLabel) ? (opts.vectorIcon.has_value() ? 7.0f * s : 6.0f * s) : 0.0f;
    ImVec2 const textSz   = hasLabel ? ImGui::CalcTextSize(label) : ImVec2{0.0f, 0.0f};
    float const  totalW   = iconW + gap + textSz.x;
    float        curX     = minPos.x + (size.x - totalW) * 0.5f;
    float const  midY     = (minPos.y + maxPos.y) * 0.5f;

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

void applyStepTick(EditorShellPanels& panels, EditorFrameContext const& ctx, int delta, int totalTicks) {
    if (!ctx.state.paused) {
        ctx.submitAction({playback::state::EditorActionType::TogglePause});
    }
    int const cur    = panels.timeline.displayTick(ctx);
    int const target = std::clamp(cur + delta, 0, std::max(0, totalTicks));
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
    auto&                     stepRepeat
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

        if (enabled && ImGui::IsItemActivated()) {
            stepRepeat.delta             = def.delta;
            stepRepeat.pressTimeSec      = now;
            stepRepeat.lastRepeatTimeSec = now;
            applyStepTick(panels, ctx, def.delta, totalTicks);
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
                    applyStepTick(panels, ctx, def.delta, totalTicks);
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
    if (drawGlowingPlayButton("##transport-play", playDiameter, ctx.state.paused, allowInput, s, playTip.c_str())) {
        ctx.submitAction({playback::state::EditorActionType::TogglePause});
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

void drawKeyframeActionButton(
    EditorFrameContext const& ctx,
    float                     width,
    float                     height,
    float                     rounding,
    int                       currentTick,
    bool                      exportActive,
    float                     s
) {
    auto const        project       = ctx.state.project;
    bool const        hasProject    = project != nullptr;
    std::string const addKeyBlocked = ctx.ui.timelineCapabilities.addCameraKeyframeBlockedReason;
    std::string       targetCamId;
    bool              keyExistsAtTick = false;
    if (hasProject && !exportActive) {
        auto const target = state::editing::ClipOps::resolveCameraKeyframeTarget(*project, ctx.selection, currentTick);
        if (target.block == state::editing::ClipOps::CameraKeyframeBlock::KeyframeExists) {
            targetCamId     = state::editing::ClipOps::resolveKeyframeTargetCamera(*project, ctx.selection);
            keyExistsAtTick = !targetCamId.empty();
        }
    }
    bool const canUpdateAtTick = hasProject && !exportActive && keyExistsAtTick;
    bool const canAddAtTick    = hasProject && !exportActive && addKeyBlocked.empty();

    std::string const label   = canUpdateAtTick ? "playback.refactorEditor.compact.updateKeyframe"_tr()
                                                : "playback.refactorEditor.compactShell.keyframeShort"_tr();
    bool const        enabled = canUpdateAtTick || canAddAtTick;
    std::string const tip =
        !enabled ? (exportActive ? "playback.refactorEditor.timeline.whyExporting"_tr() : addKeyBlocked)
                 : (canUpdateAtTick ? label : "playback.refactorEditor.compactShell.addKeyframeTooltip"_tr());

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
        if (canUpdateAtTick) {
            playback::state::EditorAction action{playback::state::EditorActionType::CaptureKeyframeFromView};
            action.id   = targetCamId;
            action.tick = currentTick;
            ctx.submitAction(std::move(action));
        } else {
            ctx.dispatch(state::editor::actions::AddCameraKeyframeAtPlayhead{});
        }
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
    int const   minVis = std::max(0, centerTick - 400);
    int const   maxVis = std::min(totalTicks, centerTick + 400);
    int const   firstT = (minVis / 20) * 20;
    for (int t = firstT; t <= maxVis; t += 20) {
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
    float const s        = std::clamp(displayW / 1280.0f, 0.72f, 1.45f);

    core::ui::DisplayMetrics dm = ctx.displayMetrics;
    if (dm.framebufferWidth <= 0.0f || dm.framebufferHeight <= 0.0f) {
        dm.framebufferWidth  = displayW;
        dm.framebufferHeight = displayH;
    }
    core::ui::RectF const safeRect = core::ui::computeSafeRect(dm);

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
    if (panels.viewport.gameTexture() == ImTextureID{}) {
        viewportFlags |= ImGuiWindowFlags_NoBackground;
    }
    if (ImGui::Begin("##CompactViewport", nullptr, viewportFlags)) {
        panels.viewport.draw(ctx, /*maximized=*/false);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);

    // 2. Mutual exclusivity, external drawer redirect & focus-mode sync.
    if (ctx.ui.inspectorDrawerOpen) {
        ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
        ctx.dispatch(state::editor::actions::OpenCompactMenu{});
    }
    if (ctx.ui.compactTimelineExpanded != mPrevTimelineExpanded) {
        mMultiTrackOpen = ctx.ui.compactTimelineExpanded;
    }
    if (ctx.ui.viewportMaximized != mPrevViewportMaximized) {
        mFocusCleanMode = ctx.ui.viewportMaximized;
        if (mFocusCleanMode) {
            mMultiTrackOpen = false;
        }
    }
    mPrevViewportMaximized = ctx.ui.viewportMaximized;

    bool const modalOpen     = (ctx.ui.activeModal != state::editor::EditorModal::None);
    bool const tickInputOpen = ctx.ui.tickInput.open;
    bool const popupOpen     = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);

    if (modalOpen || tickInputOpen) {
        mStepRepeat = {};
    }

    bool escapeConsumed = false;
    if (!popupOpen && !modalOpen && !tickInputOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (mFocusCleanMode) {
            mFocusCleanMode = false;
            ctx.dispatch(state::editor::actions::SetViewportMaximized{false});
            escapeConsumed = true;
        } else if (mMultiTrackOpen) {
            mMultiTrackOpen = false;
            escapeConsumed  = true;
        }
    }

    ImGuiWindowFlags const overlayFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    int const totalTicks  = std::max(1, ctx.state.totalTicks);
    int const currentTick = std::clamp(panels.timeline.displayTick(ctx), 0, totalTicks);
    bool      repeatUsed  = false;

    // 3. Top-left obsidian glass capsule (!mFocusCleanMode && !modalOpen && !tickInputOpen).
    if (!mFocusCleanMode && !modalOpen && !tickInputOpen) {
        float const pillX   = safeRect.x + 24.0f * s;
        float const pillY   = safeRect.y + 18.0f * s;
        float const pillH   = 56.0f * s;
        float const btnH    = 44.0f * s;
        float const btnY    = (pillH - btnH) * 0.5f;
        float const padX    = 8.0f * s;
        float const menuW   = 86.0f * s;
        float const actionW = 44.0f * s;
        float const fullW   = 44.0f * s;
        float const gap     = 4.0f * s;
        float const divGap  = 6.0f * s;
        float const pillW   = padX * 2.0f + menuW + divGap * 2.0f + actionW * 2.0f + gap + divGap * 2.0f + fullW;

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
        std::string const menuLabel = "playback.refactorEditor.compact.menuTitle"_tr();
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
        std::string const focusTip = "playback.refactorEditor.compactShell.focusPreview"_tr();
        if (compactButton(
                "##tl-fullscreen",
                nullptr,
                {fullW, btnH},
                {.style      = ButtonStyle::Flat,
                 .circle     = true,
                 .vectorIcon = widgets::VectorIcon::Maximize,
                 .tooltip    = focusTip.c_str()},
                s
            )) {
            mMultiTrackOpen = false;
            mFocusCleanMode = true;
            ctx.dispatch(state::editor::actions::SetCompactTimelineExpanded{false});
            ctx.dispatch(state::editor::actions::SetViewportMaximized{true});
        }
        ImGui::End();
    }

    // 3b. Top-right obsidian glass capsule in fullscreen clean mode (strictly clear of top-center HUD exclusion).
    if (mFocusCleanMode && !modalOpen && !tickInputOpen) {
        float const capH = 56.0f * s;
        float const capY = safeRect.y + 18.0f * s;
        float const minLeftX =
            std::max(safeRect.x + 24.0f * s, ctx.layoutSolution.nativeTopExclusionRect.right() + 12.0f * s);
        float const maxRightX = std::max(minLeftX + 120.0f * s, safeRect.right() - 24.0f * s);
        float const maxAvailW = maxRightX - minLeftX;

        float const       padX      = 10.0f * s;
        float const       gap       = 8.0f * s;
        float const       divGap    = 8.0f * s;
        float const       btnH      = 42.0f * s;
        float const       btnY      = (capH - btnH) * 0.5f;
        float const       playD     = 42.0f * s;
        float const       kfW       = 148.0f * s;
        float const       eyeW      = 42.0f * s;
        std::string const exitLabel = "playback.refactorEditor.compactShell.exitFocus"_tr();
        float const       exitTextW =
            std::clamp(ImGui::CalcTextSize(exitLabel.c_str()).x + 48.0f * s, 108.0f * s, 152.0f * s);

        bool  showExitText = true;
        bool  showKfBtn    = true;
        float exitW        = exitTextW;

        auto computeCapW = [&]() {
            float w = padX * 2.0f + playD + gap + eyeW + divGap * 2.0f + exitW;
            if (showKfBtn) {
                w += gap + kfW;
            }
            return w;
        };

        if (computeCapW() > maxAvailW) {
            showExitText = false;
            exitW        = btnH;
        }
        if (computeCapW() > maxAvailW) {
            showKfBtn = false;
        }

        float const capW = std::min(maxAvailW, computeCapW());
        float const capX = std::max(minLeftX, maxRightX - capW);

        ImGui::SetNextWindowPos({capX, capY});
        ImGui::SetNextWindowSize({capW, capH});
        ImGui::Begin("##CompactFocusCapsule", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(
            dl,
            winPos,
            {winPos.x + capW, winPos.y + capH},
            capH * 0.5f,
            theme::kGlassBg,
            theme::kGlassBorder
        );

        float curX = padX;
        ImGui::SetCursorPos({curX, btnY});
        std::string const playTip = ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                                     : "playback.refactorEditor.timeline.pause"_tr();
        if (drawGlowingPlayButton("##focus-play", playD, ctx.state.paused, !popupOpen, s, playTip.c_str())) {
            ctx.submitAction({playback::state::EditorActionType::TogglePause});
        }
        curX += playD + gap;

        if (showKfBtn) {
            ImGui::SetCursorPos({curX, btnY});
            drawKeyframeActionButton(ctx, kfW, btnH, btnH * 0.5f, currentTick, exportActive, s);
            curX += kfW + gap;
        }

        ImGui::SetCursorPos({curX, btnY});
        std::string const previewTip = "playback.refactorEditor.compactShell.previewToggleTooltip"_tr();
        if (compactButton(
                "##focus-autopreview",
                nullptr,
                {eyeW, btnH},
                {.style   = ButtonStyle::Flat,
                 .enabled = !popupOpen,
                 .active  = ctx.ui.autoPreviewEnabled,
                 .circle  = true,
                 .icon    = ICON_EYE,
                 .tooltip = previewTip.c_str()},
                s
            )) {
            ctx.dispatch(state::editor::actions::SetAutoPreviewEnabled{!ctx.ui.autoPreviewEnabled});
        }
        curX += eyeW + divGap;
        drawCapsuleDivider(dl, winPos.x + curX, winPos.y + capH * 0.5f, capH);
        curX += divGap;

        ImGui::SetCursorPos({curX, btnY});
        if (compactButton(
                "##focus-exit",
                showExitText ? exitLabel.c_str() : nullptr,
                {exitW, btnH},
                {.style      = ButtonStyle::Flat,
                 .circle     = !showExitText,
                 .rounding   = btnH * 0.5f,
                 .vectorIcon = widgets::VectorIcon::Restore,
                 .tooltip    = exitLabel.c_str()},
                s
            )) {
            mFocusCleanMode = false;
            ctx.dispatch(state::editor::actions::SetViewportMaximized{false});
        }

        ImGui::End();
    }

    // 4. Follow-mode Reset Orbit pill (placed safely above bottom bar / multi-track sheet, avoiding top exclusion).
    if (!mFocusCleanMode && !modalOpen && !tickInputOpen && !exportActive && ctx.state.followingRecordedPlayer
        && ctx.state.followThirdPerson) {
        std::string const resetLabel = "playback.refactorEditor.compactShell.resetOrbit"_tr();
        float const       pillH      = 44.0f * s;
        float const       pillW      = std::max(110.0f * s, ImGui::CalcTextSize(resetLabel.c_str()).x + 44.0f * s);
        float const       bottomTop  = displayH - 20.0f * s - (mMultiTrackOpen ? 364.0f * s : 72.0f * s);
        float const       pillX      = safeRect.right() - 24.0f * s - pillW;
        float const       pillY      = std::max(safeRect.y + 110.0f * s, bottomTop - 12.0f * s - pillH);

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
    }

    // 5. Main view single bottom bar (!mFocusCleanMode && !mMultiTrackOpen && !modalOpen && !tickInputOpen).
    if (!mFocusCleanMode && !mMultiTrackOpen && !modalOpen && !tickInputOpen) {
        float const barX = 24.0f * s;
        float const barW = std::max(320.0f * s, displayW - 48.0f * s);
        float const barH = 72.0f * s;
        float const barY = displayH - 20.0f * s - barH;

        ImGui::SetNextWindowPos({barX, barY});
        ImGui::SetNextWindowSize({barW, barH});
        ImGui::Begin("##CompactBottomBar", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(
            dl,
            winPos,
            {winPos.x + barW, winPos.y + barH},
            barH * 0.5f,
            theme::kGlassBg,
            theme::kGlassBorder
        );

        float const padX       = 12.0f * s;
        float const stepSide   = 46.0f * s;
        float const playD      = 50.0f * s;
        float const tGap       = 4.0f * s;
        float const divGap     = 8.0f * s;
        float const gap        = 6.0f * s;
        float const chipH      = 46.0f * s;
        float const chipY      = (barH - chipH) * 0.5f;
        float const playY      = (barH - playD) * 0.5f;
        float const transportW = 4.0f * stepSide + playD + 4.0f * tGap;
        float const tickChipW  = 128.0f * s;
        float const keyBtnW    = 148.0f * s;
        float const multiBtnW  = 104.0f * s;

        ImGui::SetCursorPos({padX, playY});
        drawTransportCluster(panels, ctx, s, stepSide, playD, tGap, totalTicks, !popupOpen, repeatUsed, mStepRepeat);

        float const div1X = padX + transportW + divGap;
        drawCapsuleDivider(dl, winPos.x + div1X, winPos.y + barH * 0.5f, barH);

        float const tickX = div1X + divGap;
        ImGui::SetCursorPos({tickX, chipY});
        drawTickChip(ctx, tickChipW, chipH, chipH * 0.5f, currentTick, totalTicks, s, !popupOpen);

        float const rightStart = barW - padX - multiBtnW - gap - keyBtnW;
        float const sliderX    = tickX + tickChipW + gap * 2.0f;
        float const sliderW    = std::max(64.0f * s, rightStart - sliderX - gap * 2.0f);

        // Full-width flexible scrubber slider.
        ImGui::SetCursorPos({sliderX, chipY});
        ImGui::InvisibleButton("##compact-bottom-slider", {sliderW, chipH});
        bool const sliderHovered = !popupOpen && ImGui::IsItemHovered();
        bool const sliderActive  = !popupOpen && ImGui::IsItemActive();

        float const trackH   = 6.0f * s;
        float const knobR    = 13.0f * s;
        float const railMinX = winPos.x + sliderX + knobR;
        float const railMaxX = std::max(railMinX + 1.0f, winPos.x + sliderX + sliderW - knobR);
        float const railY    = winPos.y + barH * 0.5f;

        if (sliderActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            mScrubbingSlider = true;
            float const norm = std::clamp((io.MousePos.x - railMinX) / (railMaxX - railMinX), 0.0f, 1.0f);
            int const   seek =
                std::clamp(static_cast<int>(std::lround(norm * static_cast<float>(totalTicks))), 0, totalTicks);
            panels.timeline.seekTo(ctx, seek);
        } else if (mScrubbingSlider) {
            mScrubbingSlider = false;
        }

        dl->AddRectFilled(
            {railMinX, railY - trackH * 0.5f},
            {railMaxX, railY + trackH * 0.5f},
            IM_COL32(255, 255, 255, 32),
            trackH * 0.5f
        );

        float const curNorm = std::clamp(static_cast<float>(currentTick) / static_cast<float>(totalTicks), 0.0f, 1.0f);
        float const knobX   = railMinX + (railMaxX - railMinX) * curNorm;
        dl->AddRectFilled(
            {railMinX, railY - trackH * 0.5f},
            {knobX, railY + trackH * 0.5f},
            theme::kAccent,
            trackH * 0.5f
        );

        if (ctx.ui.exportUi.startTick && ctx.ui.exportUi.endTick) {
            int const   sTick = std::clamp(*ctx.ui.exportUi.startTick, 0, totalTicks);
            int const   eTick = std::clamp(*ctx.ui.exportUi.endTick, 0, totalTicks);
            float const ex0 =
                railMinX
                + (railMaxX - railMinX) * (static_cast<float>(std::min(sTick, eTick)) / static_cast<float>(totalTicks));
            float const ex1 =
                railMinX
                + (railMaxX - railMinX) * (static_cast<float>(std::max(sTick, eTick)) / static_cast<float>(totalTicks));
            dl->AddRectFilled(
                {ex0, railY - trackH * 0.5f},
                {std::max(ex0 + 2.0f, ex1), railY + trackH * 0.5f},
                kExportGold,
                trackH * 0.5f
            );
        }

        dl->AddCircleFilled({knobX, railY}, knobR, kPrimaryGlyph, 24);
        if (sliderHovered || mScrubbingSlider) {
            dl->AddCircle({knobX, railY}, knobR + 2.5f * s, theme::withAlpha(theme::kAccent, 0x88), 24, 2.0f * s);
        }

        ImGui::SetCursorPos({rightStart, chipY});
        drawKeyframeActionButton(ctx, keyBtnW, chipH, chipH * 0.5f, currentTick, exportActive, s);

        ImGui::SetCursorPos({barW - padX - multiBtnW, chipY});
        std::string const multiLabel = "playback.refactorEditor.compact.multitrack"_tr();
        if (compactButton(
                "##compact-multitrack-btn",
                multiLabel.c_str(),
                {multiBtnW, chipH},
                {.style = ButtonStyle::GlassChip, .enabled = !popupOpen, .rounding = chipH * 0.5f, .icon = ICON_LIST},
                s
            )) {
            mMultiTrackOpen = true;
            ctx.dispatch(state::editor::actions::SetCompactTimelineExpanded{true});
        }

        ImGui::End();
    }

    // 6. Full-width focused multi-track sheet (!mFocusCleanMode && mMultiTrackOpen && !modalOpen && !tickInputOpen).
    if (!mFocusCleanMode && mMultiTrackOpen && !modalOpen && !tickInputOpen) {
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

        float const addTrackX = padX + sceneW + gap;
        float const addTrackW = 98.0f * s;
        ImGui::SetCursorPos({addTrackX, topBtnY});
        ImVec2 const      trackMin = ImGui::GetCursorScreenPos();
        ImVec2 const      trackMax{trackMin.x + addTrackW, trackMin.y + topBtnH};
        std::string const addTrackLabel = "+" + "playback.refactorEditor.compactShell.camera"_tr();
        if (compactButton(
                "##mt-add-track-btn",
                addTrackLabel.c_str(),
                {addTrackW, topBtnH},
                {.style = ButtonStyle::GlassChip, .enabled = hasProject && !exportActive, .rounding = topRound},
                s
            )) {
            widgets::openAnchoredPopup("##compact-add-track-menu", trackMin, trackMax);
        }

        float const mtTickX = addTrackX + addTrackW + gap;
        float const mtTickW = 128.0f * s;
        ImGui::SetCursorPos({mtTickX, topBtnY});
        drawTickChip(ctx, mtTickW, topBtnH, topRound, currentTick, totalTicks, s, !popupOpen);

        // Right-aligned top row actions: [Split] [Marker] [+Keyframe] | [Collapse].
        float const collapseW = 86.0f * s;
        float const kfW       = 144.0f * s;
        float const markerW   = 82.0f * s;
        float const splitW    = 82.0f * s;
        float       rx        = sheetW - padX - collapseW;

        ImGui::SetCursorPos({rx, topBtnY});
        std::string const collapseLabel = "playback.refactorEditor.compact.collapse"_tr();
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
        rx -= (divGap + kfW);
        ImGui::SetCursorPos({rx, topBtnY});
        drawKeyframeActionButton(ctx, kfW, topBtnH, topRound, currentTick, exportActive, s);

        rx -= (markerW + gap);
        ImGui::SetCursorPos({rx, topBtnY});
        std::string const markerLabel = "playback.refactorEditor.compactShell.addMarker"_tr();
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
        bool const        canSplit = hasProject && !exportActive && ctx.ui.timelineCapabilities.canSplitClipAtPlayhead;
        std::string const splitLabel = "playback.refactorEditor.compactShell.splitShort"_tr();
        if (compactButton(
                "##mt-split",
                splitLabel.c_str(),
                {splitW, topBtnH},
                {.style = ButtonStyle::Flat, .enabled = canSplit, .rounding = topRound, .icon = ICON_SPLIT},
                s
            )) {
            ctx.dispatch(state::editor::actions::SplitClipAtPlayhead{});
        }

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
            !popupOpen,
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
        drawTransportCluster(panels, ctx, s, stepSide, playD, tGap, totalTicks, !popupOpen, repeatUsed, mStepRepeat);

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
                    int const   seek =
                        std::clamp(static_cast<int>(std::lround(norm * static_cast<float>(totalTicks))), 0, totalTicks);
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
        float const barTop   = mTickInputBar.draw(ctx, mSoftKeyboardHeightPx, &escapeConsumed);
        float const previewH = std::min(180.0f * s, std::max(96.0f * s, barTop - safeRect.y - 24.0f * s));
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
