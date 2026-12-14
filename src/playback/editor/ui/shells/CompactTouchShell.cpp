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
#include <string>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr ImU32 kSurfaceBg      = IM_COL32(15, 18, 25, 232);
constexpr ImU32 kSheetBg        = IM_COL32(15, 18, 25, 242);
constexpr ImU32 kTrackWellBg    = IM_COL32(12, 15, 21, 224);
constexpr ImU32 kSurfaceBorder  = IM_COL32(255, 255, 255, 28);
constexpr ImU32 kBtnRestBg      = IM_COL32(255, 255, 255, 14);
constexpr ImU32 kBtnHoverBg     = IM_COL32(255, 255, 255, 26);
constexpr ImU32 kBtnActiveBg    = IM_COL32(255, 255, 255, 42);
constexpr ImU32 kPrimaryBlue    = IM_COL32(0x25, 0x63, 0xeb, 0xff); // #2563EB WCAG AA
constexpr ImU32 kPrimaryBlueHov = IM_COL32(0x3b, 0x82, 0xf6, 0xff);
constexpr ImU32 kPrimaryBlueAct = IM_COL32(0x1d, 0x4e, 0xd8, 0xff);
constexpr ImU32 kPrimaryGlyph   = IM_COL32(0xf8, 0xfa, 0xfc, 0xff); // #F8FAFC
constexpr ImU32 kExportGold     = IM_COL32(0xf5, 0x9e, 0x0b, 0xc0);
constexpr ImU32 kPlayheadWhite  = IM_COL32(0xf8, 0xfa, 0xfc, 0xf2);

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

struct PillButtonOptions {
    bool        enabled{true};
    bool        primaryBlue{false};
    bool        circle{false};
    bool        accentText{false};
    float       rounding{14.0f};
    char const* icon{nullptr};
    bool        pencilIcon{false};
    char const* tooltip{nullptr};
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

    ImU32 fill = kBtnRestBg;
    if (opts.primaryBlue) {
        fill = !opts.enabled ? IM_COL32(0x25, 0x63, 0xeb, 0x66)
             : held          ? kPrimaryBlueAct
             : hovered       ? kPrimaryBlueHov
                             : kPrimaryBlue;
    } else if (opts.enabled) {
        fill = held ? kBtnActiveBg : hovered ? kBtnHoverBg : kBtnRestBg;
    } else {
        fill = IM_COL32(255, 255, 255, 6);
    }

    if (opts.circle) {
        float const  radius = std::min(size.x, size.y) * 0.46f;
        ImVec2 const center{(minPos.x + maxPos.x) * 0.5f, (minPos.y + maxPos.y) * 0.5f};
        dl->AddCircleFilled(center, radius, fill, 32);
    } else {
        dl->AddRectFilled(minPos, maxPos, fill, opts.rounding);
        if (hovered && opts.enabled) {
            dl->AddRect(minPos, maxPos, theme::kGlassBorderHi, opts.rounding, 0, 1.0f);
        }
    }

    ImU32 const fg = opts.primaryBlue ? kPrimaryGlyph
                   : !opts.enabled    ? theme::kTextDim
                   : opts.accentText  ? theme::kAccent
                                      : kPrimaryGlyph;

    bool const   hasIcon  = (opts.icon != nullptr && *opts.icon != '\0') || opts.pencilIcon;
    bool const   hasLabel = (label != nullptr && *label != '\0');
    float const  iconW    = hasIcon ? std::max(14.0f * s, metrics::iconGlyph()) : 0.0f;
    float const  gap      = (hasIcon && hasLabel) ? 6.0f * s : 0.0f;
    ImVec2 const textSz   = hasLabel ? ImGui::CalcTextSize(label) : ImVec2{0.0f, 0.0f};
    float const  totalW   = iconW + gap + textSz.x;
    float        curX     = minPos.x + (size.x - totalW) * 0.5f;
    float const  midY     = (minPos.y + maxPos.y) * 0.5f;

    if (opts.icon != nullptr && *opts.icon != '\0') {
        ImVec2 const glyphSz = ImGui::CalcTextSize(opts.icon);
        dl->AddText({curX + (iconW - glyphSz.x) * 0.5f, midY - glyphSz.y * 0.5f}, fg, opts.icon);
        curX += iconW + gap;
    } else if (opts.pencilIcon) {
        drawPencilGlyph(dl, {curX + iconW * 0.5f, midY}, 14.0f * s, fg);
        curX += iconW + gap;
    }

    if (hasLabel) {
        dl->AddText({curX, midY - textSz.y * 0.5f}, fg, label);
    }

    return opts.enabled && clicked;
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
    int                       totalTicks,
    bool                      allowInput,
    bool&                     repeatUsed,
    auto&                     stepRepeat
) {
    float const btnSide = 72.0f * s;
    float const gap     = 6.0f * s;
    float const round   = 16.0f * s;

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

    auto drawStepBtn = [&](StepDef const& def) {
        int const    cur     = panels.timeline.displayTick(ctx);
        bool const   atBound = (def.delta < 0 && cur <= 0) || (def.delta > 0 && cur >= totalTicks);
        bool const   enabled = allowInput && !atBound;
        ImVec2 const pos     = ImGui::GetCursorScreenPos();
        compactButton(def.id, def.label, {btnSide, btnSide}, {.enabled = enabled, .rounding = round}, s);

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
        ImGui::SetCursorScreenPos({pos.x + btnSide + gap, pos.y});
    };

    for (auto const& def : kLeftSteps) {
        drawStepBtn(def);
    }

    ImVec2 const      playPos = ImGui::GetCursorScreenPos();
    std::string const playTip =
        ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr() : "playback.refactorEditor.timeline.pause"_tr();
    if (compactButton(
            "##transport-play",
            nullptr,
            {btnSide, btnSide},
            {.enabled     = allowInput,
             .primaryBlue = true,
             .circle      = true,
             .icon        = ctx.state.paused ? ICON_PLAY : ICON_PAUSE,
             .tooltip     = playTip.c_str()},
            s
        )) {
        ctx.submitAction({playback::state::EditorActionType::TogglePause});
    }
    ImGui::SetCursorScreenPos({playPos.x + btnSide + gap, playPos.y});

    for (auto const& def : kRightSteps) {
        drawStepBtn(def);
    }
}

void drawTickChip(
    EditorFrameContext const& ctx,
    float                     width,
    float                     height,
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
            {.enabled = allowInput, .rounding = 14.0f * s, .pencilIcon = true},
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
            {.enabled    = enabled,
             .accentText = canUpdateAtTick,
             .rounding   = 14.0f * s,
             .icon       = ICON_ADD_KEYFRAME,
             .tooltip    = tip.c_str()},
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

    drawSurfaceCard(dl, minPos, maxPos, rounding, kSheetBg, kSurfaceBorder);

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

    // 2. Mutual exclusivity & external drawer redirect.
    if (ctx.ui.inspectorDrawerOpen) {
        ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
        ctx.dispatch(state::editor::actions::OpenCompactMenu{});
    }
    if (ctx.ui.compactTimelineExpanded != mPrevTimelineExpanded) {
        mMultiTrackOpen = ctx.ui.compactTimelineExpanded;
    }

    bool const modalOpen     = (ctx.ui.activeModal != state::editor::EditorModal::None);
    bool const tickInputOpen = ctx.ui.tickInput.open;
    bool const popupOpen     = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);

    if (modalOpen || tickInputOpen) {
        mStepRepeat = {};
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
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    int const totalTicks  = std::max(1, ctx.state.totalTicks);
    int const currentTick = std::clamp(panels.timeline.displayTick(ctx), 0, totalTicks);
    bool      repeatUsed  = false;

    // 3. Top-left 3-button frosted pill (kept visible when multi-track is open; hidden on modal/tickInput).
    if (!modalOpen && !tickInputOpen) {
        float const pillX = safeRect.x + 24.0f * s;
        float const pillY = safeRect.y + 18.0f * s;
        float const pillW = 252.0f * s;
        float const pillH = 72.0f * s;

        ImGui::SetNextWindowPos({pillX, pillY});
        ImGui::SetNextWindowSize({pillW, pillH});
        ImGui::Begin("##CompactTopLeftPill", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(dl, winPos, {winPos.x + pillW, winPos.y + pillH}, 18.0f * s, kSurfaceBg, kSurfaceBorder);

        float const pad     = 4.0f * s;
        float const btnH    = pillH - 8.0f * s;
        float const menuW   = 92.0f * s;
        float const actionW = 70.0f * s;
        float const gap     = 6.0f * s;
        ImGui::SetCursorPos({pad, pad});
        std::string const menuLabel = "playback.refactorEditor.compact.menuTitle"_tr();
        if (compactButton(
                "##tl-menu",
                menuLabel.c_str(),
                {menuW, btnH},
                {.rounding = 14.0f * s, .icon = ICON_LIST},
                s
            )) {
            ctx.dispatch(state::editor::actions::OpenCompactMenu{});
        }

        ImGui::SetCursorPos({pad + menuW + gap, pad});
        std::string const undoLabel = "playback.refactorEditor.compactShell.undo"_tr();
        if (compactButton(
                "##tl-undo",
                nullptr,
                {actionW, btnH},
                {.enabled  = ctx.state.canUndo && !exportActive,
                 .rounding = 14.0f * s,
                 .icon     = ICON_UNDO,
                 .tooltip  = undoLabel.c_str()},
                s
            )) {
            ctx.dispatch(state::editor::actions::Undo{});
        }

        ImGui::SetCursorPos({pad + menuW + gap + actionW + gap, pad});
        std::string const redoLabel = "playback.refactorEditor.compactShell.redo"_tr();
        if (compactButton(
                "##tl-redo",
                nullptr,
                {actionW, btnH},
                {.enabled  = ctx.state.canRedo && !exportActive,
                 .rounding = 14.0f * s,
                 .icon     = ICON_REDO,
                 .tooltip  = redoLabel.c_str()},
                s
            )) {
            ctx.dispatch(state::editor::actions::Redo{});
        }
        ImGui::End();
    }

    // 4. Follow-mode Reset Orbit pill (placed safely above bottom bar / multi-track sheet, avoiding top exclusion).
    if (!modalOpen && !tickInputOpen && !exportActive && ctx.state.followingRecordedPlayer
        && ctx.state.followThirdPerson) {
        std::string const resetLabel = "playback.refactorEditor.compactShell.resetOrbit"_tr();
        float const       pillH      = 44.0f * s;
        float const       pillW      = std::max(110.0f * s, ImGui::CalcTextSize(resetLabel.c_str()).x + 44.0f * s);
        float const       bottomTop  = displayH - 24.0f * s - (mMultiTrackOpen ? 360.0f * s : 84.0f * s);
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
            kSurfaceBg,
            kSurfaceBorder
        );
        ImGui::SetCursorPos({0.0f, 0.0f});
        if (compactButton(
                "##reset-orbit",
                resetLabel.c_str(),
                {pillW, pillH},
                {.rounding = pillH * 0.5f, .icon = ICON_RESET},
                s
            )) {
            ctx.dispatch(state::editor::actions::ResetThirdPersonOrbit{});
        }
        ImGui::End();
    }

    // 5. Main view single bottom bar (!mMultiTrackOpen && !modalOpen && !tickInputOpen).
    if (!mMultiTrackOpen && !modalOpen && !tickInputOpen) {
        float const barX = 24.0f * s;
        float const barW = std::max(320.0f * s, displayW - 48.0f * s);
        float const barH = 84.0f * s;
        float const barY = displayH - 24.0f * s - barH;

        ImGui::SetNextWindowPos({barX, barY});
        ImGui::SetNextWindowSize({barW, barH});
        ImGui::Begin("##CompactBottomBar", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(dl, winPos, {winPos.x + barW, winPos.y + barH}, 20.0f * s, kSurfaceBg, kSurfaceBorder);

        float const padX       = 8.0f * s;
        float const ctrlY      = 6.0f * s;
        float const ctrlH      = 72.0f * s;
        float const gap        = 6.0f * s;
        float const transportW = 5.0f * 72.0f * s + 4.0f * gap;
        float const tickChipW  = 144.0f * s;
        float const keyBtnW    = 144.0f * s;
        float const multiBtnW  = 104.0f * s;

        ImGui::SetCursorPos({padX, ctrlY});
        drawTransportCluster(panels, ctx, s, totalTicks, !popupOpen, repeatUsed, mStepRepeat);

        float const tickX = padX + transportW + gap;
        ImGui::SetCursorPos({tickX, ctrlY});
        drawTickChip(ctx, tickChipW, ctrlH, currentTick, totalTicks, s, !popupOpen);

        float const rightStart = barW - padX - multiBtnW - gap - keyBtnW;
        float const sliderX    = tickX + tickChipW + gap * 2.0f;
        float const sliderW    = std::max(64.0f * s, rightStart - sliderX - gap * 2.0f);

        // Full-width flexible scrubber slider.
        ImGui::SetCursorPos({sliderX, ctrlY});
        ImGui::InvisibleButton("##compact-bottom-slider", {sliderW, ctrlH});
        bool const sliderHovered = !popupOpen && ImGui::IsItemHovered();
        bool const sliderActive  = !popupOpen && ImGui::IsItemActive();

        float const trackH   = 8.0f * s;
        float const knobR    = 18.0f * s;
        float const railMinX = winPos.x + sliderX + knobR;
        float const railMaxX = std::max(railMinX + 1.0f, winPos.x + sliderX + sliderW - knobR);
        float const railY    = winPos.y + ctrlY + ctrlH * 0.5f;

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
            IM_COL32(255, 255, 255, 36),
            trackH * 0.5f
        );

        float const curNorm = std::clamp(static_cast<float>(currentTick) / static_cast<float>(totalTicks), 0.0f, 1.0f);
        float const knobX   = railMinX + (railMaxX - railMinX) * curNorm;
        dl->AddRectFilled(
            {railMinX, railY - trackH * 0.5f},
            {knobX, railY + trackH * 0.5f},
            kPrimaryBlue,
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
            dl->AddCircle({knobX, railY}, knobR + 2.0f * s, theme::withAlpha(kPrimaryBlue, 0x88), 24, 2.0f * s);
        }

        ImGui::SetCursorPos({rightStart, ctrlY});
        drawKeyframeActionButton(ctx, keyBtnW, ctrlH, currentTick, exportActive, s);

        ImGui::SetCursorPos({barW - padX - multiBtnW, ctrlY});
        std::string const multiLabel = "playback.refactorEditor.compact.multitrack"_tr();
        if (compactButton(
                "##compact-multitrack-btn",
                multiLabel.c_str(),
                {multiBtnW, ctrlH},
                {.enabled = !popupOpen, .rounding = 14.0f * s},
                s
            )) {
            mMultiTrackOpen = true;
            ctx.dispatch(state::editor::actions::SetCompactTimelineExpanded{true});
        }

        ImGui::End();
    }

    // 6. Full-width focused multi-track sheet (mMultiTrackOpen && !modalOpen && !tickInputOpen).
    if (mMultiTrackOpen && !modalOpen && !tickInputOpen) {
        float const sheetX = 24.0f * s;
        float const sheetW = std::max(320.0f * s, displayW - 48.0f * s);
        float const sheetH = 360.0f * s;
        float const sheetY = displayH - 24.0f * s - sheetH;

        ImGui::SetNextWindowPos({sheetX, sheetY});
        ImGui::SetNextWindowSize({sheetW, sheetH});
        ImGui::Begin("##CompactMultiTrackSheet", nullptr, overlayFlags);
        ImVec2 const winPos = ImGui::GetWindowPos();
        ImDrawList*  dl     = ImGui::GetWindowDrawList();
        drawSurfaceCard(dl, winPos, {winPos.x + sheetW, winPos.y + sheetH}, 20.0f * s, kSheetBg, kSurfaceBorder);

        // Top-center drag handle (72x6*s) to collapse downward.
        float const handleBandH = 22.0f * s;
        float const handleW     = 72.0f * s;
        float const handleH     = 6.0f * s;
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
        dl->AddRectFilled({hx, hy}, {hx + handleW, hy + handleH}, IM_COL32(255, 255, 255, 140), handleH * 0.5f);

        // Top row (66*s).
        float const padX       = 10.0f * s;
        float const gap        = 6.0f * s;
        float const topRowY    = handleBandH;
        float const topRowH    = 66.0f * s;
        float const topBtnH    = 58.0f * s;
        float const topBtnY    = topRowY + (topRowH - topBtnH) * 0.5f;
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
                {.enabled = hasProject && !exportActive, .rounding = 12.0f * s},
                s
            )) {
            widgets::openAnchoredPopup("##compact-scene-menu", sceneMin, sceneMax);
        }

        float const addTrackX = padX + sceneW + gap;
        float const addTrackW = 100.0f * s;
        ImGui::SetCursorPos({addTrackX, topBtnY});
        ImVec2 const      trackMin = ImGui::GetCursorScreenPos();
        ImVec2 const      trackMax{trackMin.x + addTrackW, trackMin.y + topBtnH};
        std::string const addTrackLabel = "+" + "playback.refactorEditor.compactShell.camera"_tr();
        if (compactButton(
                "##mt-add-track-btn",
                addTrackLabel.c_str(),
                {addTrackW, topBtnH},
                {.enabled = hasProject && !exportActive, .rounding = 12.0f * s},
                s
            )) {
            widgets::openAnchoredPopup("##compact-add-track-menu", trackMin, trackMax);
        }

        float const mtTickX = addTrackX + addTrackW + gap;
        float const mtTickW = 136.0f * s;
        ImGui::SetCursorPos({mtTickX, topBtnY});
        drawTickChip(ctx, mtTickW, topBtnH, currentTick, totalTicks, s, !popupOpen);

        // Right-aligned top row actions: [Split] [Marker] [+Keyframe] [Collapse].
        float const collapseW = 92.0f * s;
        float const kfW       = 136.0f * s;
        float const markerW   = 88.0f * s;
        float const splitW    = 88.0f * s;
        float       rx        = sheetW - padX - collapseW;

        ImGui::SetCursorPos({rx, topBtnY});
        std::string const collapseLabel = "playback.refactorEditor.compact.collapse"_tr();
        if (compactButton(
                "##mt-collapse",
                collapseLabel.c_str(),
                {collapseW, topBtnH},
                {.rounding = 12.0f * s, .icon = ICON_CHEVRON_DOWN},
                s
            )) {
            mMultiTrackOpen = false;
        }

        rx -= (kfW + gap);
        ImGui::SetCursorPos({rx, topBtnY});
        drawKeyframeActionButton(ctx, kfW, topBtnH, currentTick, exportActive, s);

        rx -= (markerW + gap);
        ImGui::SetCursorPos({rx, topBtnY});
        std::string const markerLabel = "playback.refactorEditor.compactShell.addMarker"_tr();
        if (compactButton(
                "##mt-marker",
                markerLabel.c_str(),
                {markerW, topBtnH},
                {.enabled = hasProject && !exportActive, .rounding = 12.0f * s, .icon = ICON_ADD_MARKER},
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
                {.enabled = canSplit, .rounding = 12.0f * s, .icon = ICON_SPLIT},
                s
            )) {
            ctx.dispatch(state::editor::actions::SplitClipAtPlayhead{});
        }

        // Middle tracks area.
        float const bottomRowH = 72.0f * s;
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

        // Bottom row (72*s): Left 5-button transport + Right overview bar (click cycles 1x/2x/4x, drag seeks).
        float const botY       = sheetH - bottomPadY - bottomRowH;
        float const transportW = 5.0f * 72.0f * s + 4.0f * gap;
        ImGui::SetCursorPos({padX, botY});
        drawTransportCluster(panels, ctx, s, totalTicks, !popupOpen, repeatUsed, mStepRepeat);

        float const ovX = padX + transportW + gap * 2.0f;
        float const ovW = std::max(80.0f * s, sheetW - padX - ovX);
        ImGui::SetCursorPos({ovX, botY});
        ImGui::InvisibleButton("##mt-overview-bar", {ovW, bottomRowH});
        bool const ovActive = !popupOpen && ImGui::IsItemActive();

        ImVec2 const ovMin{winPos.x + ovX, winPos.y + botY + 14.0f * s};
        ImVec2 const ovMax{winPos.x + ovX + ovW, winPos.y + botY + bottomRowH - 14.0f * s};
        dl->AddRectFilled(ovMin, ovMax, kTrackWellBg, 10.0f * s);
        dl->AddRect(ovMin, ovMax, kSurfaceBorder, 10.0f * s);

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
