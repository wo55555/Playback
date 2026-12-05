#include "playback/editor/ui/shells/CompactTouchShell.h"

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/CompactLayoutModel.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ranges>
#include <string>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

[[nodiscard]] std::string formatSpeedTag(float speed) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%gx", static_cast<double>(speed));
    return std::string(buf);
}

[[nodiscard]] float measurePillWidth(char const* label, float minWidth, char const* icon, float scale, bool hasDot = false) {
    bool const  hasLabel = label && *label != '\0';
    float const padX     = (hasLabel ? 10.0f : 8.0f) * scale;
    float const iconW    = icon ? metrics::iconGlyph() : 0.0f;
    float const iconGap  = (icon && hasLabel) ? 6.0f * scale : 0.0f;
    float const textW    = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const dotW     = (hasDot && hasLabel) ? 10.0f * scale : 0.0f;
    return std::max(minWidth, padX * 2.0f + iconW + iconGap + textW + dotW);
}

void drawChevronGlyph(ImDrawList* drawList, ImVec2 center, float size, bool pointUp, ImU32 color, float scale) {
    float const halfW = size * 0.24f;
    float const halfH = size * 0.13f;
    float const dir   = pointUp ? -1.0f : 1.0f;
    ImVec2 const pts[3]{
        {center.x - halfW, center.y - dir * halfH},
        {center.x,         center.y + dir * halfH},
        {center.x + halfW, center.y - dir * halfH},
    };
    drawList->AddPolyline(pts, 3, color, ImDrawFlags_None, std::max(1.5f, 1.8f * scale));
}

struct TouchButtonStyle {
    bool  active{false};
    bool  enabled{true};
    bool  primaryAccent{false};
    bool  dangerTone{false};
    bool  subtle{false};
    bool  pillShape{false};
    ImU32 statusDotColor{0};
};

bool touchActionButton(
    char const*             id,
    char const*             label,
    ImVec2                  size,
    TouchButtonStyle const& style,
    float                   scale,
    char const*             icon         = nullptr,
    char const*             tooltip      = nullptr,
    bool                    allowTooltip = false
) {
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!style.enabled);
    bool const clicked = ImGui::InvisibleButton(id, size);
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    bool const accentOn = style.active || style.primaryAccent;
    ImU32      fill     = theme::kButton;
    ImU32      border   = theme::kButtonBorder;

    if (!style.enabled) {
        fill   = theme::withAlpha(style.subtle ? theme::kButtonSubtle : theme::kButton, 0x70);
        border = theme::withAlpha(theme::kButtonBorder, 0x50);
    } else if (accentOn) {
        fill   = held ? theme::kButtonPrimaryActive : hovered ? theme::kButtonPrimaryHover : theme::kButtonPrimary;
        border = theme::kButtonPrimaryBorder;
    } else if (style.dangerTone) {
        fill   = held ? theme::kButtonDangerActive : hovered ? theme::kButtonDangerHover : theme::kButtonSubtle;
        border = (hovered || held) ? theme::kButtonDangerBorder : theme::kButtonSubtleBorder;
    } else if (style.subtle) {
        fill   = held ? theme::kButtonSubtleActive : hovered ? theme::kButtonSubtleHover : theme::kButtonSubtle;
        border = (hovered || held) ? theme::kButtonBorder : theme::kButtonSubtleBorder;
    } else {
        fill   = held ? theme::kButtonActive : hovered ? theme::kButtonHover : theme::kButton;
        border = theme::kButtonBorder;
    }

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  rounding = style.pillShape ? (size.y * 0.5f) : (theme::kButtonRounding * scale);
    ImVec2 const maxPos{origin.x + size.x, origin.y + size.y};
    drawList->AddRectFilled(origin, maxPos, fill, rounding);
    drawList->AddRect(origin, maxPos, border, rounding, 0, 1.0f);

    ImU32 textColor = !style.enabled ? theme::kTextDim : accentOn ? theme::kIconHighlight : theme::kText;
    ImU32 iconColor = !style.enabled ? theme::kTextDim
                    : (accentOn || hovered || held) ? theme::kIconHighlight
                                                    : theme::kIconInactive;
    if (style.enabled && style.dangerTone && (hovered || held)) {
        textColor = theme::kButtonDangerText;
        iconColor = theme::kButtonDangerText;
    }

    bool const  hasLabel  = label && *label != '\0';
    float const textW     = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const iconBox   = icon ? metrics::iconGlyph() : 0.0f;
    float const iconGap   = (icon && hasLabel) ? 6.0f * scale : 0.0f;
    float const dotRadius = 3.0f * scale;
    float const dotSlot   = (style.statusDotColor != 0 && hasLabel) ? (dotRadius * 2.0f + 5.0f * scale) : 0.0f;
    float const totalW    = iconBox + iconGap + textW + dotSlot;
    float       cursorX   = origin.x + (size.x - totalW) * 0.5f;
    float const centreY   = origin.y + size.y * 0.5f;
    float const textDrawY = hasLabel ? widgets::textYForCentre(centreY, label) : centreY;

    if (icon) {
        float const iconCentreY = hasLabel ? widgets::textInkCentre(textDrawY, label) : centreY;
        widgets::drawIconAtCentre(drawList, icon, {cursorX + iconBox * 0.5f, iconCentreY}, iconColor);
        cursorX += iconBox + iconGap;
    }
    if (hasLabel) {
        drawList->AddText({cursorX, textDrawY}, textColor, label);
        cursorX += textW;
    }
    if (style.statusDotColor != 0) {
        ImVec2 const dotCenter = hasLabel
                                   ? ImVec2{cursorX + 5.0f * scale + dotRadius, centreY}
                                   : ImVec2{maxPos.x - 6.5f * scale, origin.y + 6.5f * scale};
        drawList->AddCircleFilled(dotCenter, dotRadius + 1.0f, theme::kBgHeader, 12);
        drawList->AddCircleFilled(dotCenter, dotRadius, style.statusDotColor, 12);
    }

    if (allowTooltip && tooltip && *tooltip != '\0') {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

[[nodiscard]] std::string elideCompactLabel(std::string_view text, float maxWidth) {
    std::string out{text};
    if (maxWidth <= 0.0f || ImGui::CalcTextSize(out.c_str()).x <= maxWidth) return out;
    float const ellipsisW = ImGui::CalcTextSize("…").x;
    while (!out.empty() && ImGui::CalcTextSize(out.c_str()).x + ellipsisW > maxWidth) {
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();
        if (!out.empty()) out.pop_back();
    }
    return out + "…";
}

[[nodiscard]] char const* cameraModeIcon(state::editing::model::CameraKeyframeMode mode) {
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

bool touchVectorButton(
    char const*         id,
    widgets::VectorIcon icon,
    ImVec2              size,
    bool                enabled,
    bool                primaryAccent,
    bool                pillShape,
    float               scale,
    char const*         tooltip,
    bool                allowTooltip
) {
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, size);
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    auto*        drawList = ImGui::GetWindowDrawList();
    ImVec2 const centre{origin.x + size.x * 0.5f, origin.y + size.y * 0.5f};
    float const  minDim = std::min(size.x, size.y);
    float const  radius = minDim * 0.5f;

    if (primaryAccent) {
        ImU32 fill   = !enabled ? theme::withAlpha(theme::kButtonPrimary, 0x55)
                     : held     ? theme::kButtonPrimaryActive
                     : hovered  ? theme::kButtonPrimaryHover
                                : theme::kButtonPrimary;
        ImU32 border = !enabled ? theme::withAlpha(theme::kButtonPrimaryBorder, 0x45)
                                : theme::withAlpha(theme::kButtonPrimaryBorder, 0xd8);
        if (enabled) {
            int const ringAlpha = held ? 0x70 : hovered ? 0x58 : 0x38;
            drawList->AddCircle(
                centre,
                radius + 2.0f * scale,
                theme::withAlpha(theme::kAccent, ringAlpha),
                32,
                std::max(1.2f, 1.5f * scale)
            );
        }
        drawList->AddCircleFilled(centre, radius, fill, 32);
        drawList->AddCircle(centre, radius, border, 32, 1.2f);

        ImU32 const glyphColor = !enabled ? theme::withAlpha(theme::kIconHighlight, 0x70) : theme::kIconHighlight;
        if (icon == widgets::VectorIcon::Play) {
            // Optical X nudge (+0.09 * radius) so the right-pointing triangle feels dead-center inside the circle.
            float const cx    = centre.x + 0.09f * radius;
            float const halfH = radius * 0.42f;
            float const halfW = radius * 0.36f;
            drawList->AddTriangleFilled(
                {cx - halfW, centre.y - halfH},
                {cx - halfW, centre.y + halfH},
                {cx + halfW, centre.y},
                glyphColor
            );
        } else if (icon == widgets::VectorIcon::Pause) {
            float const barW   = std::max(2.5f, radius * 0.24f);
            float const barH   = radius * 0.42f;
            float const barGap = std::max(2.0f, radius * 0.16f);
            float const barR   = std::min(1.5f * scale, barW * 0.4f);
            drawList->AddRectFilled(
                {centre.x - barGap - barW, centre.y - barH},
                {centre.x - barGap, centre.y + barH},
                glyphColor,
                barR
            );
            drawList->AddRectFilled(
                {centre.x + barGap, centre.y - barH},
                {centre.x + barGap + barW, centre.y + barH},
                glyphColor,
                barR
            );
        } else {
            widgets::drawVectorIcon(drawList, centre, minDim * 0.92f, glyphColor, icon);
        }
    } else {
        if (enabled && (hovered || held)) {
            ImU32 const  hoverFill = held ? theme::kButtonActive : theme::withAlpha(theme::kButtonHover, 0xc8);
            float const  rounding  = pillShape ? radius : (theme::kButtonRounding * scale);
            ImVec2 const maxPos{origin.x + size.x, origin.y + size.y};
            drawList->AddRectFilled(origin, maxPos, hoverFill, rounding);
        }

        ImU32 const glyphColor = !enabled           ? theme::withAlpha(theme::kTextDim, 0x55)
                               : (hovered || held)  ? theme::kIconHighlight
                                                    : theme::withAlpha(theme::kTextDim, 0xee);
        widgets::drawVectorIcon(drawList, centre, minDim * 0.88f, glyphColor, icon);
    }

    if (allowTooltip && tooltip && *tooltip != '\0') {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

bool touchChevronToggleButton(
    char const* id,
    char const* label,
    ImVec2      size,
    bool        expanded,
    float       scale,
    char const* tooltip,
    bool        allowTooltip
) {
    ImVec2 const origin  = ImGui::GetCursorScreenPos();
    bool const   clicked = ImGui::InvisibleButton(id, size);
    bool const   hovered = ImGui::IsItemHovered();
    bool const   held    = ImGui::IsItemActive();

    ImU32 const fill = expanded ? (held ? theme::kButtonPrimaryActive : hovered ? theme::kButtonPrimaryHover : theme::kButtonPrimary)
                                : (held ? theme::kButtonActive : hovered ? theme::kButtonHover : theme::kButton);
    ImU32 const border = expanded ? theme::kButtonPrimaryBorder : theme::kButtonBorder;

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  rounding = size.y * 0.5f;
    ImVec2 const maxPos{origin.x + size.x, origin.y + size.y};
    drawList->AddRectFilled(origin, maxPos, fill, rounding);
    drawList->AddRect(origin, maxPos, border, rounding, 0, 1.0f);

    ImU32 const glyphColor = (expanded || hovered || held) ? theme::kIconHighlight : theme::kIconInactive;
    ImU32 const textColor  = expanded ? theme::kIconHighlight : theme::kText;

    bool const  hasLabel = label && *label != '\0';
    float const chevBox  = metrics::iconGlyph();
    float const gap      = hasLabel ? 5.0f * scale : 0.0f;
    float const textW    = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const totalW   = chevBox + gap + textW;
    float       cursorX  = origin.x + (size.x - totalW) * 0.5f;
    float const centreY  = origin.y + size.y * 0.5f;

    drawChevronGlyph(drawList, {cursorX + chevBox * 0.5f, centreY}, chevBox * 1.1f, !expanded, glyphColor, scale);
    cursorX += chevBox + gap;
    if (hasLabel) {
        drawList->AddText({cursorX, widgets::textYForCentre(centreY, label)}, textColor, label);
    }

    if (allowTooltip && tooltip && *tooltip != '\0') {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

} // namespace

void CompactTouchShell::draw(ReplayEditor& editor, PanelContext const& ctx) {
    (void)mFlySpeedTier;
    ImVec2 const                    displaySize = ImGui::GetIO().DisplaySize;
    core::ui::CompactSafeRect const safe =
        core::ui::computeSafeAreaRect(ctx.displayMetrics.safeArea, displaySize.x, displaySize.y);

    float const scale         = metrics::scale();
    float const dpiScale      = std::max(0.5f, ctx.tokens.dpiScale);
    float const minHit        = std::max(metrics::iconButton(), ctx.tokens.minHitSizePx);
    bool const  allowTooltips = ctx.tokens.enableHoverTooltips;

    if (editor.isViewportMaximized()) {
        bool const overlayPassthrough =
            ports::platformHost().traits().usesOverlayViewport && !editor.hasGameTexture();
        if (!overlayPassthrough) {
            float const safeX = std::floor(safe.minX);
            float const safeY = std::floor(safe.minY);
            float const safeW = std::max(1.0f, std::ceil(safe.minX + safe.width) - safeX);
            float const safeH = std::max(1.0f, std::ceil(safe.minY + safe.height) - safeY);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::SetNextWindowPos({safeX, safeY});
            ImGui::SetNextWindowSize({safeW, safeH});
            ImGui::Begin(
                "##CompactFullscreenViewport",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
            );
            editor.mViewportPanel.draw(ctx, true);
            ImGui::End();
            ImGui::PopStyleVar(2);
            return;
        }

        // Android live 3D scene: leave the viewport transparent and non-interactive so touches pass
        // straight through to native Spectator controls, and draw only a slim top-center capsule.
        int const  total          = std::max(0, ctx.state.totalTicks);
        int const  currentTick    = std::clamp(ctx.state.currentTick, 0, total);
        bool const canStepBack    = total > 0 && currentTick > 0;
        bool const canStepForward = total > 0 && currentTick < total;

        std::string const timecode =
            widgets::formatTick(currentTick) + " / " + widgets::formatTick(total);

        float const padX    = 10.0f * scale;
        float const padY    = 6.0f * scale;
        float const gap     = 5.0f * scale;
        float const rowGap  = 4.0f * scale;
        float const scrubH  = std::max(14.0f * scale, 16.0f * dpiScale);
        float const btnBase = std::clamp(minHit * 0.85f, 30.0f * dpiScale, std::max(30.0f * dpiScale, safe.height * 0.10f));
        float const tcW     = ImGui::CalcTextSize(timecode.c_str()).x + 8.0f * scale;
        float const maxBarW = std::max(120.0f, safe.width - 16.0f * scale);
        float const maxBtnW = std::max(24.0f, (maxBarW - padX * 2.0f - tcW - gap * 5.0f) / 5.0f);
        float const btnSize = std::min(btnBase, maxBtnW);
        float const barW    = std::min(maxBarW, padX * 2.0f + btnSize * 5.0f + tcW + gap * 5.0f);
        float const barH    = padY * 2.0f + btnSize + rowGap + scrubH;
        float const barX    = std::floor(safe.minX + (safe.width - barW) * 0.5f);
        float const barY    = std::floor(safe.minY + 8.0f * scale);

        editor.mShellOverlayRect = {
            {barX,        barY       },
            {barX + barW, barY + barH}
        };

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * scale);
        ImGui::SetNextWindowPos({barX, barY});
        ImGui::SetNextWindowSize({barW, barH});
        ImGui::Begin(
            "##CompactFullscreenTimelineBar",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus
        );

        ImVec2 const winOrigin = ImGui::GetWindowPos();
        ImDrawList*  dl        = ImGui::GetWindowDrawList();
        float const  rounding  = 14.0f * scale;
        dl->AddRectFilled(
            winOrigin,
            {winOrigin.x + barW, winOrigin.y + barH},
            theme::withAlpha(theme::kBgPanel, 0xd8),
            rounding
        );
        dl->AddRect(
            winOrigin,
            {winOrigin.x + barW, winOrigin.y + barH},
            theme::withAlpha(theme::kBorder, 0xe8),
            rounding,
            0,
            1.0f
        );

        using widgets::VectorIcon;
        ImGui::SetCursorPos({padX, padY});
        if (touchVectorButton(
                "##fs-step-back",
                VectorIcon::StepBack,
                {btnSize, btnSize},
                canStepBack,
                false,
                true,
                scale,
                "playback.refactorEditor.timeline.previousTick"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.seekRelative(-1);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##fs-play-pause",
                ctx.state.paused ? VectorIcon::Play : VectorIcon::Pause,
                {btnSize, btnSize},
                total > 0,
                true,
                true,
                scale,
                (ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                  : "playback.refactorEditor.timeline.pause"_tr())
                    .c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::TogglePause});
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##fs-step-fwd",
                VectorIcon::StepForward,
                {btnSize, btnSize},
                canStepForward,
                false,
                true,
                scale,
                "playback.refactorEditor.timeline.nextTick"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.seekRelative(1);
        }
        ImGui::SameLine(0.0f, gap);
        {
            ImVec2 const tcOrigin = ImGui::GetCursorScreenPos();
            float const  tcTextW  = ImGui::CalcTextSize(timecode.c_str()).x;
            float const  tcTextX  = tcOrigin.x + (tcW - tcTextW) * 0.5f;
            float const  tcTextY  = widgets::textYForCentre(tcOrigin.y + btnSize * 0.5f, timecode.c_str());
            dl->AddText({tcTextX, tcTextY}, theme::kText, timecode.c_str());
            ImGui::Dummy({tcW, btnSize});
        }
        ImGui::SameLine(0.0f, gap);
        {
            std::string const addKeyLabel   = "playback.refactorEditor.compactShell.addKeyframe"_tr();
            std::string const blockedReason = ctx.commands.addCameraKeyframeBlockedReason();
            bool const        canAddKey     = ctx.state.project != nullptr && blockedReason.empty();
            if (touchActionButton(
                    "##fs-add-key",
                    "",
                    {btnSize, btnSize},
                    {.enabled = canAddKey, .primaryAccent = true, .pillShape = true},
                    scale,
                    ICON_ADD_KEYFRAME,
                    !blockedReason.empty() ? blockedReason.c_str() : addKeyLabel.c_str(),
                    allowTooltips || !blockedReason.empty()
                )) {
                if (!ctx.commands.addCameraKeyframeAtPlayhead()) {
                    (void)ctx.commands.addKeyframeAtPlayhead();
                }
            }
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##fs-exit",
                VectorIcon::Restore,
                {btnSize, btnSize},
                true,
                false,
                true,
                scale,
                "playback.refactorEditor.viewport.exitFullscreen"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.toggleViewportMaximized();
        }

        // Row 2: thin interactive mini scrub track
        float const scrubLocalY = padY + btnSize + rowGap;
        float const scrubPadX   = padX + 4.0f * scale;
        float const trackMinX   = winOrigin.x + scrubPadX;
        float const trackMaxX   = std::max(trackMinX + 1.0f, winOrigin.x + barW - scrubPadX);
        float const railCenterY = winOrigin.y + scrubLocalY + scrubH * 0.5f;
        float const railH       = std::max(3.5f, 4.0f * scale);

        ImGui::SetCursorPos({padX, scrubLocalY});
        ImGui::InvisibleButton("##fs-scrubber", {std::max(1.0f, barW - padX * 2.0f), scrubH});
        bool const scrubHovered = ImGui::IsItemHovered();
        bool const scrubActive  = ImGui::IsItemActive();

        if (total > 0 && (scrubActive || ImGui::IsItemClicked())) {
            mScrubbingMiniBar = scrubActive;
            int const targetTick =
                core::ui::miniScrubberTickFromX(ImGui::GetIO().MousePos.x, trackMinX, trackMaxX, total);
            if (targetTick != currentTick) {
                ctx.commands.seekTo(targetTick);
            }
        } else if (!scrubActive) {
            mScrubbingMiniBar = false;
        }

        dl->AddRectFilled(
            {trackMinX, railCenterY - railH * 0.5f},
            {trackMaxX, railCenterY + railH * 0.5f},
            theme::kRangeTrack,
            railH * 0.5f
        );

        float const thumbX =
            total > 0 ? core::ui::miniScrubberXFromTick(currentTick, trackMinX, trackMaxX, total) : trackMinX;
        if (total > 0 && thumbX > trackMinX) {
            dl->AddRectFilled(
                {trackMinX, railCenterY - railH * 0.5f},
                {thumbX, railCenterY + railH * 0.5f},
                theme::kAccent,
                railH * 0.5f
            );
        }

        if (total > 0 && ctx.state.project != nullptr) {
            float const dHalf = std::max(2.5f, 3.0f * scale);
            ImU32 const kfCol = theme::withAlpha(theme::kSelected, 0xd8);
            for (auto const& cam : ctx.state.project->cameras) {
                if (!cam.enabled || cam.keysByTick.empty()) continue;
                float lastDrawnX = -1000.0f;
                for (auto const& [tick, kf] : cam.keysByTick) {
                    (void)kf;
                    float const kx = core::ui::miniScrubberXFromTick(tick, trackMinX, trackMaxX, total);
                    if (std::abs(kx - lastDrawnX) < 3.0f) continue;
                    lastDrawnX = kx;
                    ImVec2 const diamond[4]{
                        {kx,         railCenterY - dHalf},
                        {kx + dHalf, railCenterY        },
                        {kx,         railCenterY + dHalf},
                        {kx - dHalf, railCenterY        },
                    };
                    dl->AddConvexPolyFilled(diamond, 4, kfCol);
                }
            }
        }

        if (total > 0) {
            float const thumbR = (mScrubbingMiniBar || scrubHovered) ? (6.5f * scale) : (5.0f * scale);
            if (mScrubbingMiniBar || scrubHovered) {
                dl->AddCircleFilled(
                    {thumbX, railCenterY},
                    thumbR + 4.5f * scale,
                    theme::withAlpha(theme::kAccent, mScrubbingMiniBar ? 0x55 : 0x35),
                    20
                );
            }
            dl->AddCircleFilled({thumbX, railCenterY}, thumbR, theme::kIconHighlight, 18);
            dl->AddCircle({thumbX, railCenterY}, thumbR, theme::kAccent, 18, 1.6f);
        }

        ImGui::End();
        ImGui::PopStyleVar(3);
        return;
    }

    // Bidirectional sync with external timeline expand/collapse commands when not mid-drag.
    bool const externalExpanded = ctx.commands.isCompactTimelineExpanded();
    if (!mDraggingSheet) {
        if (externalExpanded && mSheetDetent == core::ui::TimelineSheetDetent::Collapsed) {
            mSheetDetent = core::ui::TimelineSheetDetent::Compact;
        } else if (!externalExpanded && mSheetDetent != core::ui::TimelineSheetDetent::Collapsed) {
            mSheetDetent = core::ui::TimelineSheetDetent::Collapsed;
        }
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        mSheetDetent    = core::ui::snapTimelineDetent(mDragSheetRatio);
        mDraggingSheet  = false;
        mDragSheetRatio = -1.0f;
        ctx.commands.setCompactTimelineExpanded(mSheetDetent != core::ui::TimelineSheetDetent::Collapsed);
    }

    bool const timelineExpanded = mDraggingSheet
                                    ? (mDragSheetRatio > 0.05f)
                                    : (mSheetDetent != core::ui::TimelineSheetDetent::Collapsed);

    core::ui::CompactWorkspaceInput const layoutInput{
        safe,
        dpiScale,
        scale,
        minHit,
        ctx.tokens.drawerWidthRatio,
        mSheetDetent,
        mDraggingSheet ? mDragSheetRatio : -1.0f,
        !timelineExpanded
    };
    core::ui::CompactWorkspaceLayout const layout = core::ui::computeCompactWorkspaceLayout(layoutInput);

    // Snap vertical splits to integer pixels and anchor the bottom edge to displaySize.y to avoid 1-2px bottom seams.
    float const safeX         = std::floor(safe.minX);
    float const safeW         = std::max(1.0f, std::ceil(safe.minX + safe.width) - safeX);
    float const topBarY       = std::floor(layout.topBarY);
    float const topBarH       = std::max(1.0f, std::floor(layout.topBarHeight));
    float const viewportY     = topBarY + topBarH;
    float const dockY         = std::floor(layout.dockY);
    float const viewportH     = std::max(1.0f, dockY - viewportY);
    float const screenBottomY = std::ceil(displaySize.y);
    bool const  hasTimeline   = layout.timelineHeight > 0.0f;
    float const dockH         = hasTimeline
                                  ? std::max(1.0f, std::floor(layout.dockTotalHeight))
                                  : std::max(1.0f, screenBottomY - dockY);
    float const timelineY     = dockY + dockH;
    float const timelineH     = hasTimeline ? std::max(1.0f, screenBottomY - timelineY) : 0.0f;

    bool const drawerOpen      = ctx.commands.isInspectorDrawerOpen();
    bool const popupOpen       = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const guidesPopupOpen = ImGui::IsPopupOpen("##compact-guides-popup");
    bool const exportActive    = exporting::isExportActive(ctx.state.exportStatus.state);

    ImGuiWindowFlags const panelLayer = ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGuiWindowFlags const baseFlags  = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                      | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | panelLayer;
    ImGuiWindowFlags const inputBlock     = popupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;
    ImGuiWindowFlags const bgOverlayBlock = (popupOpen || drawerOpen) ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    // 1. Full-width viewport
    {
        bool const overlayPassthrough =
            ports::platformHost().traits().usesOverlayViewport && !editor.hasGameTexture();
        ImGui::SetNextWindowPos({safeX, viewportY});
        ImGui::SetNextWindowSize({safeW, viewportH});
        if (overlayPassthrough) {
            ImGui::SetNextWindowBgAlpha(0.0f);
        }
        ImGui::Begin(
            "##CompactViewportPanel",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
                | (overlayPassthrough ? ImGuiWindowFlags_NoBackground : ImGuiWindowFlags_None)
        );
        editor.mViewportPanel.draw(ctx, false);
        ImGui::End();

        editor.mDetailsPanel.exportPage().setPreviewArea(
            {safeX, viewportY},
            {safeX + safeW, viewportY + viewportH},
            drawerOpen ? (safeX + safeW - layout.drawerWidth) : (safeX + safeW)
        );
    }

    // 2. Persistent Bottom Dock (Sheet Handle + Inline Mini Scrubber + Ergonomic Transport Row)
    {
        ImGui::SetNextWindowPos({safeX, dockY});
        ImGui::SetNextWindowSize({safeW, dockH});
        ImGui::Begin(
            "##CompactTransportBar",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
        );
        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(origin, {origin.x + safeW, origin.y + dockH}, theme::kBgHeader);
        drawList->AddLine({origin.x, origin.y}, {origin.x + safeW, origin.y}, theme::kBorder);
        if (hasTimeline) {
            drawList->AddLine(
                {origin.x, origin.y + dockH - 1.0f},
                {origin.x + safeW, origin.y + dockH - 1.0f},
                theme::kBorder
            );
        }

        int const  total          = std::max(0, ctx.state.totalTicks);
        int const  currentTick    = std::clamp(ctx.state.currentTick, 0, total);
        bool const canStepBack    = total > 0 && currentTick > 0;
        bool const canStepForward = total > 0 && currentTick < total;

        // 2a. Top Draggable Sheet Handle
        if (layout.sheetHandleHeight > 0.0f) {
            ImGui::SetCursorPos({0.0f, 0.0f});
            ImGui::InvisibleButton("##compact-sheet-handle", {safe.width, layout.sheetHandleHeight});
            bool const handleHovered = ImGui::IsItemHovered();
            bool const handleActive  = ImGui::IsItemActive();

            if (handleActive && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                ImVec2 const dragDelta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                if (mDraggingSheet || std::abs(dragDelta.y) > 4.0f * dpiScale) {
                    mDraggingSheet = true;
                    float const safeBottomY = safe.minY + safe.height;
                    float const chromeAboveTimeline = layout.sheetHandleHeight + layout.transportHeight;
                    float const desiredTimelineH =
                        safeBottomY - (ImGui::GetIO().MousePos.y + chromeAboveTimeline);
                    mDragSheetRatio = std::clamp(desiredTimelineH / std::max(1.0f, safe.height), 0.0f, 0.65f);
                }
            }

            if (ImGui::IsItemDeactivated()) {
                if (mDraggingSheet) {
                    mSheetDetent    = core::ui::snapTimelineDetent(mDragSheetRatio);
                    mDraggingSheet  = false;
                    mDragSheetRatio = -1.0f;
                    ctx.commands.setCompactTimelineExpanded(
                        mSheetDetent != core::ui::TimelineSheetDetent::Collapsed
                    );
                } else if (handleHovered) {
                    mSheetDetent = (mSheetDetent == core::ui::TimelineSheetDetent::Collapsed)
                                     ? core::ui::TimelineSheetDetent::Compact
                                     : core::ui::TimelineSheetDetent::Collapsed;
                    ctx.commands.setCompactTimelineExpanded(
                        mSheetDetent != core::ui::TimelineSheetDetent::Collapsed
                    );
                }
            }

            float const  pillW = 38.0f * dpiScale;
            float const  pillH = std::max(3.5f, 4.0f * dpiScale);
            ImVec2 const pillMin{
                origin.x + (safe.width - pillW) * 0.5f,
                origin.y + (layout.sheetHandleHeight - pillH) * 0.5f
            };
            ImVec2 const pillMax{pillMin.x + pillW, pillMin.y + pillH};
            ImU32 const  pillCol = mDraggingSheet ? theme::kAccent
                                 : (handleHovered || handleActive) ? theme::kIconActive
                                                                   : theme::kRangeThumb;
            drawList->AddRectFilled(pillMin, pillMax, pillCol, pillH * 0.5f);
        }

        // 2b. Inline Mini Scrub Bar (shown when timeline sheet is collapsed)
        if (layout.miniScrubberHeight > 0.0f) {
            float const scrubY      = layout.sheetHandleHeight;
            float const padX        = metrics::gutter() + 8.0f * scale;
            float const trackMinX   = origin.x + padX;
            float const trackMaxX   = std::max(trackMinX + 1.0f, origin.x + safe.width - padX);
            float const trackW      = trackMaxX - trackMinX;
            float const railCenterY = origin.y + scrubY + layout.miniScrubberHeight * 0.5f;
            float const railH       = std::max(4.0f, 5.0f * scale);

            ImGui::SetCursorPos({std::max(0.0f, padX - 8.0f * scale), scrubY});
            ImGui::InvisibleButton(
                "##compact-mini-scrubber",
                {std::min(safe.width, trackW + 16.0f * scale), layout.miniScrubberHeight}
            );
            bool const scrubHovered = ImGui::IsItemHovered();
            bool const scrubActive  = ImGui::IsItemActive();

            if (total > 0 && (scrubActive || ImGui::IsItemClicked())) {
                mScrubbingMiniBar = scrubActive;
                int const targetTick =
                    core::ui::miniScrubberTickFromX(ImGui::GetIO().MousePos.x, trackMinX, trackMaxX, total);
                if (targetTick != currentTick) {
                    ctx.commands.seekTo(targetTick);
                }
            } else if (!scrubActive) {
                mScrubbingMiniBar = false;
            }

            // Rounded track rail
            drawList->AddRectFilled(
                {trackMinX, railCenterY - railH * 0.5f},
                {trackMaxX, railCenterY + railH * 0.5f},
                theme::kRangeTrack,
                railH * 0.5f
            );

            // Export [inTick, outTick] highlight band
            int const expIn  = ctx.commands.exportStartTick();
            int const expOut = ctx.commands.exportEndTick();
            if (total > 0 && expIn >= 0 && expOut > expIn) {
                float const inX  = core::ui::miniScrubberXFromTick(expIn, trackMinX, trackMaxX, total);
                float const outX = core::ui::miniScrubberXFromTick(expOut, trackMinX, trackMaxX, total);
                drawList->AddRectFilled(
                    {inX, railCenterY - railH * 0.5f - 1.0f},
                    {outX, railCenterY + railH * 0.5f + 1.0f},
                    theme::withAlpha(theme::kAccent, 0x48),
                    railH * 0.5f
                );
                drawList->AddLine(
                    {inX, railCenterY - railH * 1.1f},
                    {inX, railCenterY + railH * 1.1f},
                    theme::kAccent,
                    1.5f
                );
                drawList->AddLine(
                    {outX, railCenterY - railH * 1.1f},
                    {outX, railCenterY + railH * 1.1f},
                    theme::kAccent,
                    1.5f
                );
            }

            // Progress fill up to currentTick
            float const thumbX =
                total > 0 ? core::ui::miniScrubberXFromTick(currentTick, trackMinX, trackMaxX, total) : trackMinX;
            if (total > 0 && thumbX > trackMinX) {
                drawList->AddRectFilled(
                    {trackMinX, railCenterY - railH * 0.5f},
                    {thumbX, railCenterY + railH * 0.5f},
                    theme::kAccent,
                    railH * 0.5f
                );
            }

            // Subtle gold diamond ticks for active scene camera keyframes
            if (total > 0 && ctx.state.project != nullptr) {
                float const dHalf = std::max(3.0f, 3.5f * scale);
                ImU32 const kfCol = theme::withAlpha(theme::kSelected, 0xd8);
                for (auto const& cam : ctx.state.project->cameras) {
                    if (!cam.enabled || cam.keysByTick.empty()) continue;
                    float lastDrawnX = -1000.0f;
                    for (auto const& [tick, kf] : cam.keysByTick) {
                        (void)kf;
                        float const kx = core::ui::miniScrubberXFromTick(tick, trackMinX, trackMaxX, total);
                        if (std::abs(kx - lastDrawnX) < 3.0f) continue;
                        lastDrawnX = kx;
                        ImVec2 const diamond[4]{
                            {kx,         railCenterY - dHalf},
                            {kx + dHalf, railCenterY        },
                            {kx,         railCenterY + dHalf},
                            {kx - dHalf, railCenterY        },
                        };
                        drawList->AddConvexPolyFilled(diamond, 4, kfCol);
                    }
                }
            }

            // Circular thumb handle with soft halo while dragging/hovered
            if (total > 0) {
                float const thumbR = (mScrubbingMiniBar || scrubHovered) ? (7.5f * scale) : (6.0f * scale);
                if (mScrubbingMiniBar || scrubHovered) {
                    drawList->AddCircleFilled(
                        {thumbX, railCenterY},
                        thumbR + 5.5f * scale,
                        theme::withAlpha(theme::kAccent, mScrubbingMiniBar ? 0x55 : 0x35),
                        24
                    );
                }
                drawList->AddCircleFilled({thumbX, railCenterY}, thumbR, theme::kIconHighlight, 20);
                drawList->AddCircle({thumbX, railCenterY}, thumbR, theme::kAccent, 20, 1.8f);
            }
        }

        // 2c. Ergonomic Transport Row
        {
            float const rowTop         = layout.sheetHandleHeight + layout.miniScrubberHeight;
            float const padX           = metrics::gutter();
            float const gap            = 5.0f * scale;
            float const logicalWidthDp = safe.width / dpiScale;
            bool const  showPillLabels = layout.topBarDensity == core::ui::CompactTopBarDensity::FullLabels;
            float const maxSlotW       = std::max(28.0f, (safe.width - padX * 2.0f - gap * 6.0f) / 7.5f);
            float const btnSize        = std::min({layout.transportHeight - 4.0f * scale, minHit, maxSlotW});
            float const btnY           = rowTop + std::max(0.0f, (layout.transportHeight - btnSize) * 0.5f);

            // Left cluster: Speed pill + Canonical Camera mode pill
            std::string const speedText = formatSpeedTag(ctx.state.playbackSpeed);
            float const       speedW    = measurePillWidth(speedText.c_str(), btnSize, nullptr, scale);

            auto const  project        = ctx.state.project;
            bool const  following      = ctx.state.followingRecordedPlayer;
            auto const* selectedCamera = project ? state::editing::ClipOps::selectedCamera(*project, ctx.selection) : nullptr;
            state::editing::model::CameraEntity const* activeCamera = nullptr;
            if (!following && !ctx.state.previewFreeView && project && !ctx.state.activeCameraId.empty()) {
                auto const it =
                    std::ranges::find(project->cameras, ctx.state.activeCameraId, &state::editing::model::CameraEntity::id);
                if (it != project->cameras.end()) activeCamera = &*it;
            }
            state::editing::model::CameraEntity const* chipCamera = activeCamera;

            char const* camIcon  = ICON_CAMERA;
            std::string camLabel = "playback.refactorEditor.compactShell.cameraFree"_tr();
            if (following) {
                if (ctx.state.followThirdPerson) {
                    camIcon  = ICON_USER;
                    camLabel = "playback.refactorEditor.compactShell.cameraFollow3p"_tr();
                } else {
                    camIcon  = ICON_EYE;
                    camLabel = "playback.refactorEditor.compactShell.cameraFollow1p"_tr();
                }
            } else if (activeCamera) {
                camLabel = elideCompactLabel(activeCamera->name, 116.0f * scale);
                auto const activeMode =
                    ctx.state.cameraTimeline
                        ? ctx.state.cameraTimeline->shotAt(ctx.state.currentTick).mode
                        : state::editing::model::CameraKeyframeMode::Interpolated;
                camIcon = cameraModeIcon(activeMode);
            } else if (selectedCamera && !ctx.state.previewFreeView) {
                chipCamera = selectedCamera;
                camLabel   = elideCompactLabel(selectedCamera->name, 116.0f * scale);
                if (!selectedCamera->keysByTick.empty()) {
                    auto const upper = selectedCamera->keysByTick.upper_bound(ctx.state.currentTick);
                    if (upper != selectedCamera->keysByTick.begin()) camIcon = cameraModeIcon(std::prev(upper)->second.mode);
                }
            }
            char const* const camBtnText = showPillLabels ? camLabel.c_str() : "";
            float const       camW       = measurePillWidth(camBtnText, btnSize, camIcon, scale);

            // Right cluster: + Keyframe primary accent button + Timeline expand/collapse toggle
            std::string const addKeyLabel   = "playback.refactorEditor.compactShell.addKeyframe"_tr();
            std::string const blockedReason = ctx.commands.addCameraKeyframeBlockedReason();
            bool const        canAddKey     = ctx.state.project != nullptr && blockedReason.empty();
            char const* const addKeyText    = showPillLabels ? addKeyLabel.c_str() : "";
            float const       addKeyW       = measurePillWidth(addKeyText, btnSize, ICON_ADD_KEYFRAME, scale);

            std::string const tlLabel = timelineExpanded
                                          ? "playback.refactorEditor.compactShell.timelineCollapse"_tr()
                                          : "playback.refactorEditor.compactShell.timelineExpand"_tr();
            char const* const tlText  = showPillLabels ? tlLabel.c_str() : "";
            float const       tlW     = measurePillWidth(tlText, btnSize, ICON_CHEVRON_DOWN, scale);

            // Center transport capsule sizing (auto-drops skip-start/skip-end on ultra-narrow <460dp or tight fit)
            float const leftW         = speedW + gap + camW;
            float const rightW        = addKeyW + gap + tlW;
            float const playW         = btnSize;
            float const capPadX       = 6.0f * scale;
            float const capPadY       = std::min(3.0f * scale, std::max(1.0f, (layout.transportHeight - btnSize) * 0.5f));
            float const fullCenterW   = btnSize * 4.0f + playW + gap * 4.0f;
            float const compactCtrW   = btnSize * 2.0f + playW + gap * 2.0f;
            float const availCenterW  = safeW - padX * 2.0f - leftW - rightW - gap * 2.0f - capPadX * 2.0f;
            bool const  showSkipEdges = logicalWidthDp >= 460.0f && availCenterW >= fullCenterW;
            float const centerW       = showSkipEdges ? fullCenterW : compactCtrW;

            // Draw Left cluster
            ImGui::SetCursorPos({padX, btnY});
            if (touchActionButton(
                    "##compact-speed-pill",
                    speedText.c_str(),
                    {speedW, btnSize},
                    {.active = ImGui::IsPopupOpen("##compact-speed-popup"), .subtle = true, .pillShape = true},
                    scale,
                    nullptr,
                    "playback.refactorEditor.compactShell.speed"_tr().c_str(),
                    allowTooltips
                )) {
                widgets::openAnchoredPopup("##compact-speed-popup");
            }
            if (widgets::beginAnchoredPopup("##compact-speed-popup")) {
                for (float const spd : core::replay::playbackSpeeds()) {
                    std::string const optLabel = formatSpeedTag(spd);
                    bool const        selected = std::abs(ctx.state.playbackSpeed - spd) < 0.0001f;
                    if (ImGui::Selectable(optLabel.c_str(), selected, 0, {minHit * 1.6f, minHit * 0.85f})) {
                        playback::state::EditorAction action{playback::state::EditorActionType::SetPlaybackSpeed};
                        action.speed = spd;
                        ctx.submitAction(std::move(action));
                        ImGui::CloseCurrentPopup();
                    }
                }
                widgets::endAnchoredPopup();
            }

            ImGui::SameLine(0.0f, gap);
            bool const cameraMenuOpen = ImGui::IsPopupOpen("##compact-camera-menu");
            if (touchActionButton(
                    "##compact-camera-mode",
                    camBtnText,
                    {camW, btnSize},
                    {.active = following || chipCamera != nullptr || cameraMenuOpen, .subtle = true, .pillShape = true},
                    scale,
                    camIcon,
                    camLabel.c_str(),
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
                                playback::state::EditorAction follow{playback::state::EditorActionType::SetFollowRecordedPlayer};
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
                            playback::state::EditorAction follow{playback::state::EditorActionType::SetFollowRecordedPlayer};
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
                            playback::state::EditorAction follow{playback::state::EditorActionType::SetFollowRecordedPlayer};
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

            // Draw Center transport capsule cluster
            float const minCenterX = padX + leftW + gap + capPadX;
            float const maxCenterX = std::max(minCenterX, safeW - padX - rightW - gap - centerW - capPadX);
            float const centerX    = std::clamp((safeW - centerW) * 0.5f, minCenterX, maxCenterX);

            ImVec2 const capsuleMin{origin.x + centerX - capPadX, origin.y + btnY - capPadY};
            ImVec2 const capsuleMax{origin.x + centerX + centerW + capPadX, origin.y + btnY + btnSize + capPadY};
            float const  capsuleRounding = (capsuleMax.y - capsuleMin.y) * 0.5f;
            drawList->AddRectFilled(capsuleMin, capsuleMax, theme::withAlpha(theme::kInputBg, 0xdc), capsuleRounding);
            drawList->AddRect(
                capsuleMin,
                capsuleMax,
                theme::withAlpha(theme::kButtonSubtleBorder, 0xb8),
                capsuleRounding,
                0,
                1.0f
            );

            using widgets::VectorIcon;
            ImGui::SetCursorPos({centerX, btnY});
            if (showSkipEdges) {
                if (touchVectorButton(
                        "##compact-skip-start",
                        VectorIcon::SkipStart,
                        {btnSize, btnSize},
                        canStepBack,
                        false,
                        true,
                        scale,
                        "playback.refactorEditor.timeline.skipToStart"_tr().c_str(),
                        allowTooltips
                    )) {
                    editor.mTimelinePanel.seekSmartEdge(ctx, false);
                }
                ImGui::SameLine(0.0f, gap);
            }
            if (touchVectorButton(
                    "##compact-step-back",
                    VectorIcon::StepBack,
                    {btnSize, btnSize},
                    canStepBack,
                    false,
                    true,
                    scale,
                    "playback.refactorEditor.timeline.previousTick"_tr().c_str(),
                    allowTooltips
                )) {
                ctx.commands.seekRelative(-1);
            }
            ImGui::SameLine(0.0f, gap);
            if (touchVectorButton(
                    "##compact-play-pause",
                    ctx.state.paused ? VectorIcon::Play : VectorIcon::Pause,
                    {playW, btnSize},
                    total > 0,
                    true,
                    true,
                    scale,
                    (ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                      : "playback.refactorEditor.timeline.pause"_tr())
                        .c_str(),
                    allowTooltips
                )) {
                ctx.submitAction({playback::state::EditorActionType::TogglePause});
            }
            ImGui::SameLine(0.0f, gap);
            if (touchVectorButton(
                    "##compact-step-forward",
                    VectorIcon::StepForward,
                    {btnSize, btnSize},
                    canStepForward,
                    false,
                    true,
                    scale,
                    "playback.refactorEditor.timeline.nextTick"_tr().c_str(),
                    allowTooltips
                )) {
                ctx.commands.seekRelative(1);
            }
            if (showSkipEdges) {
                ImGui::SameLine(0.0f, gap);
                if (touchVectorButton(
                        "##compact-skip-end",
                        VectorIcon::SkipEnd,
                        {btnSize, btnSize},
                        canStepForward,
                        false,
                        true,
                        scale,
                        "playback.refactorEditor.timeline.skipToEnd"_tr().c_str(),
                        allowTooltips
                    )) {
                    editor.mTimelinePanel.seekSmartEdge(ctx, true);
                }
            }

            // Draw Right cluster
            float const rightX = std::max(centerX + centerW + capPadX + gap, safeW - padX - rightW);
            ImGui::SetCursorPos({rightX, btnY});
            if (touchActionButton(
                    "##compact-add-keyframe",
                    addKeyText,
                    {addKeyW, btnSize},
                    {.enabled = canAddKey, .primaryAccent = true, .pillShape = true},
                    scale,
                    ICON_ADD_KEYFRAME,
                    !blockedReason.empty() ? blockedReason.c_str() : addKeyLabel.c_str(),
                    allowTooltips || !blockedReason.empty()
                )) {
                if (!ctx.commands.addCameraKeyframeAtPlayhead()) {
                    (void)ctx.commands.addKeyframeAtPlayhead();
                }
            }
            ImGui::SameLine(0.0f, gap);
            if (touchChevronToggleButton(
                    "##compact-toggle-timeline",
                    tlText,
                    {tlW, btnSize},
                    timelineExpanded,
                    scale,
                    tlLabel.c_str(),
                    allowTooltips
                )) {
                mSheetDetent = timelineExpanded ? core::ui::TimelineSheetDetent::Collapsed
                                                : core::ui::TimelineSheetDetent::Compact;
                ctx.commands.setCompactTimelineExpanded(!timelineExpanded);
            }
        }

        ImGui::End();
    }

    // 3. Collapsible Bottom Timeline Sheet
    if (hasTimeline) {
        ImGui::SetNextWindowPos({safeX, timelineY});
        ImGui::SetNextWindowSize({safeW, timelineH});
        ImGui::Begin(
            "##CompactTimelinePanel",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
        );
        editor.mTimelinePanel.draw(ctx, !popupOpen && !drawerOpen);
        ImGui::End();
    }

    // 4. Adaptive Top Bar (also drives EditorMenuBar dialogs)
    {
        ImGui::SetNextWindowPos({safeX, topBarY});
        ImGui::SetNextWindowSize({safeW, topBarH});
        ImGui::Begin(
            "##CompactTopBar",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | inputBlock
        );
        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(origin, {origin.x + safeW, origin.y + topBarH}, theme::kBgHeader);
        drawList->AddLine(
            {origin.x, origin.y + topBarH - 1.0f},
            {origin.x + safeW, origin.y + topBarH - 1.0f},
            theme::kBorder
        );

        float const padX       = metrics::gutter();
        float const gap        = 5.0f * scale;
        float const maxTopBtnW = std::max(28.0f, (safe.width - padX * 2.0f - gap * 8.0f) / 9.0f);
        float const topBtnMin  = std::min(minHit, maxTopBtnW);
        float const btnH       = std::min(layout.topBarHeight - 4.0f * scale, minHit);
        float const btnY       = std::max(0.0f, (layout.topBarHeight - btnH) * 0.5f);

        bool const fullLabels    = layout.topBarDensity == core::ui::CompactTopBarDensity::FullLabels;
        bool const compactLabels = layout.topBarDensity == core::ui::CompactTopBarDensity::CompactLabels;

        std::string const exitLabel     = "playback.refactorEditor.compactShell.exit"_tr();
        std::string const undoLabel     = "playback.refactorEditor.compactShell.undo"_tr();
        std::string const redoLabel     = "playback.refactorEditor.compactShell.redo"_tr();
        std::string const saveLabel     = "playback.refactorEditor.compactShell.save"_tr();
        std::string const worldLabel    = "playback.refactorEditor.compactShell.world"_tr();
        std::string const exportLabel   = "playback.refactorEditor.compactShell.export"_tr();
        std::string const propsLabel    = "playback.refactorEditor.compactShell.properties"_tr();
        std::string const settingsLabel = "playback.refactorEditor.compactShell.settings"_tr();

        char const* const exitText     = fullLabels ? exitLabel.c_str() : "";
        char const* const undoText     = "";
        char const* const redoText     = "";
        char const* const saveText     = fullLabels ? saveLabel.c_str() : "";
        char const* const worldText    = (fullLabels || compactLabels) ? worldLabel.c_str() : "";
        char const* const exportText   = (fullLabels || compactLabels) ? exportLabel.c_str() : "";
        char const* const propsText    = fullLabels ? propsLabel.c_str() : "";
        char const* const settingsText = "";

        float const exitW     = measurePillWidth(exitText, topBtnMin, ICON_BACK, scale);
        float const undoW     = topBtnMin;
        float const redoW     = topBtnMin;
        float const saveW     = measurePillWidth(saveText, topBtnMin, ICON_SAVE, scale, true);
        float const worldW    = measurePillWidth(worldText, topBtnMin, ICON_WORLD, scale);
        float const exportW   = measurePillWidth(exportText, topBtnMin, ICON_EXPORT, scale);
        bool const  hasSelectionDot = !drawerOpen && ctx.selection.hasSelection();
        float const propsW          = measurePillWidth(propsText, topBtnMin, ICON_PANEL_LEFT, scale, hasSelectionDot);
        float const settingsW   = topBtnMin;
        float const fullscreenW = topBtnMin;

        // Left group: Exit | Undo | Redo | Save (with status dot)
        ImGui::SetCursorPos({padX, btnY});
        if (touchActionButton(
                "##compact-exit",
                exitText,
                {exitW, btnH},
                {.subtle = true, .pillShape = true},
                scale,
                ICON_BACK,
                exitLabel.c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::StopReplay});
        }
        ImGui::SameLine(0.0f, gap);
        if (touchActionButton(
                "##compact-undo",
                undoText,
                {undoW, btnH},
                {.enabled = ctx.state.canUndo, .subtle = true, .pillShape = true},
                scale,
                ICON_UNDO,
                undoLabel.c_str(),
                allowTooltips
            )) {
            ctx.commands.undo();
        }
        ImGui::SameLine(0.0f, gap);
        if (touchActionButton(
                "##compact-redo",
                redoText,
                {redoW, btnH},
                {.enabled = ctx.state.canRedo, .subtle = true, .pillShape = true},
                scale,
                ICON_REDO,
                redoLabel.c_str(),
                allowTooltips
            )) {
            ctx.commands.redo();
        }
        ImGui::SameLine(0.0f, gap);
        bool const  isDirty      = ctx.state.persistence.dirty;
        ImU32 const saveDotColor = ctx.state.project != nullptr ? (isDirty ? theme::kWarning : theme::kSuccess) : 0;
        std::string const saveTooltip =
            isDirty ? "playback.refactorEditor.compactShell.unsaved"_tr()
                    : "playback.refactorEditor.compactShell.saved"_tr();
        if (touchActionButton(
                "##compact-save",
                saveText,
                {saveW, btnH},
                {.enabled = ctx.state.project != nullptr, .subtle = true, .pillShape = true, .statusDotColor = saveDotColor},
                scale,
                ICON_SAVE,
                saveTooltip.c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::SaveProject});
        }

        float const leftEndX    = padX + exitW + undoW + redoW + saveW + gap * 3.0f;
        float const rightGroupW = worldW + exportW + propsW + settingsW + fullscreenW + gap * 4.0f;
        float const rightStartX = std::max(leftEndX + gap, safe.width - padX - rightGroupW);

        auto toggleDrawerPage = [&](InspectorPage target) {
            if (drawerOpen && editor.mDetailsPanel.page() == target) {
                ctx.commands.setInspectorDrawerOpen(false);
            } else {
                editor.mDetailsPanel.setPage(target);
                ctx.commands.setInspectorDrawerOpen(true);
            }
        };

        bool const worldActive    = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::World;
        bool const exportActiveCh = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::Export;
        bool const propsActive    = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::Selection;
        bool const settingsActive = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::Settings;
        bool const canExport      = ctx.state.capabilities.videoExport && ctx.state.totalTicks > 0 && !exportActive;

        // Right group: World | Export | Inspector | Settings | Fullscreen
        ImGui::SetCursorPos({rightStartX, btnY});
        if (touchActionButton(
                "##compact-world",
                worldText,
                {worldW, btnH},
                {.active = worldActive, .subtle = true, .pillShape = true},
                scale,
                ICON_WORLD,
                worldLabel.c_str(),
                allowTooltips
            )) {
            toggleDrawerPage(InspectorPage::World);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchActionButton(
                "##compact-export",
                exportText,
                {exportW, btnH},
                {.active = exportActiveCh, .enabled = canExport || exportActiveCh, .subtle = true, .pillShape = true},
                scale,
                ICON_EXPORT,
                exportLabel.c_str(),
                allowTooltips
            )) {
            if (exportActiveCh) {
                ctx.commands.setInspectorDrawerOpen(false);
            } else {
                ctx.commands.openExportDialog();
            }
        }
        ImGui::SameLine(0.0f, gap);
        ImU32 const propsDotColor = (!drawerOpen && ctx.selection.hasSelection()) ? theme::kSelected : 0;
        if (touchActionButton(
                "##compact-properties",
                propsText,
                {propsW, btnH},
                {.active = propsActive, .subtle = true, .pillShape = true, .statusDotColor = propsDotColor},
                scale,
                ICON_PANEL_LEFT,
                propsLabel.c_str(),
                allowTooltips
            )) {
            toggleDrawerPage(InspectorPage::Selection);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchActionButton(
                "##compact-settings",
                settingsText,
                {settingsW, btnH},
                {.active = settingsActive, .subtle = true, .pillShape = true},
                scale,
                ICON_SETTINGS,
                settingsLabel.c_str(),
                allowTooltips
            )) {
            toggleDrawerPage(InspectorPage::Settings);
        }
        ImGui::SameLine(0.0f, gap);
        std::string const fullscreenTooltip = "playback.refactorEditor.viewport.fullscreen"_tr(
            input::KeyMap::displayString(input::EditorKeybind::ToggleViewportMaximized)
        );
        if (touchVectorButton(
                "##compact-fullscreen",
                widgets::VectorIcon::Maximize,
                {fullscreenW, btnH},
                true,
                false,
                true,
                scale,
                fullscreenTooltip.c_str(),
                allowTooltips
            )) {
            ctx.commands.toggleViewportMaximized();
        }

        // Center: recessed timecode pill + compatibility badge when space permits
        std::string const timecode =
            widgets::formatTick(ctx.state.currentTick) + " / " + widgets::formatTick(ctx.state.totalTicks);
        float const tcPadX     = 10.0f * scale;
        float const tcPillH    = std::min(btnH, ImGui::GetFontSize() + 10.0f * scale);
        float const timecodeW  = ImGui::CalcTextSize(timecode.c_str()).x;
        float const tcPillW    = timecodeW + tcPadX * 2.0f;
        float const availGap   = rightStartX - leftEndX;

        auto const& compatReport = ctx.state.compatibilityReport;
        bool const  showCompat   = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade
                              || compatReport.mode == core::format::ReplayCompatibilityMode::Downgrade;
        bool const        isUpgrade = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade;
        std::string const compatVer = ctx.state.recordedGameVersion.empty() ? "?" : ctx.state.recordedGameVersion;

        std::string shortCompatTag;
        std::string fullCompatTag;
        float       shortPillW = 0.0f;
        float       fullPillW  = 0.0f;
        float const pillPadX   = 7.0f * scale;
        float const pillH      = std::min(btnH, ImGui::GetFontSize() + 8.0f * scale);
        if (showCompat) {
            shortCompatTag = isUpgrade ? "playback.refactorEditor.compat.upgradeTag"_tr(compatVer)
                                       : "playback.refactorEditor.compat.downgradeTag"_tr(compatVer);
            fullCompatTag  = shortCompatTag;
            if (compatReport.hasDrops()) {
                fullCompatTag += " · ";
                fullCompatTag += "playback.refactorEditor.compat.ignoredCount"_tr(compatReport.totalDropped());
            }
            shortPillW = ImGui::CalcTextSize(shortCompatTag.c_str()).x + pillPadX * 2.0f;
            fullPillW  = ImGui::CalcTextSize(fullCompatTag.c_str()).x + pillPadX * 2.0f;
        }

        std::string const* activePillText = nullptr;
        float              activePillW    = 0.0f;
        if (showCompat) {
            if (availGap >= tcPillW + fullPillW + gap * 3.0f) {
                activePillText = &fullCompatTag;
                activePillW    = fullPillW;
            } else if (availGap >= tcPillW + shortPillW + gap * 3.0f) {
                activePillText = &shortCompatTag;
                activePillW    = shortPillW;
            }
        }

        if (availGap >= tcPillW + gap * 2.0f) {
            float const totalCenterW = activePillText ? (tcPillW + gap + activePillW) : tcPillW;
            float const maxCenterX   = rightStartX - gap - totalCenterW;
            float const idealX       = (safe.width - totalCenterW) * 0.5f;
            float const clampedX     = std::clamp(idealX, leftEndX + gap, std::max(leftEndX + gap, maxCenterX));
            float const tcPillY      = std::max(0.0f, (layout.topBarHeight - tcPillH) * 0.5f);

            ImVec2 const tcMin{origin.x + clampedX, origin.y + tcPillY};
            ImVec2 const tcMax{tcMin.x + tcPillW, tcMin.y + tcPillH};
            drawList->AddRectFilled(tcMin, tcMax, theme::kInputBg, tcPillH * 0.5f);
            drawList->AddRect(tcMin, tcMax, theme::kBorder, tcPillH * 0.5f, 0, 1.0f);
            float const textDrawY = widgets::textYForCentre(tcMin.y + tcPillH * 0.5f, timecode.c_str());
            drawList->AddText({tcMin.x + tcPadX, textDrawY}, theme::kText, timecode.c_str());

            if (activePillText) {
                float const  pillX     = clampedX + tcPillW + gap;
                float const  pillY     = std::max(0.0f, (layout.topBarHeight - pillH) * 0.5f);
                ImU32 const  baseColor = isUpgrade ? theme::kAccent : theme::kWarning;
                ImU32 const  textCol   = isUpgrade ? IM_COL32(0x8c, 0xc4, 0xff, 0xff) : theme::kButtonWarningText;
                ImVec2 const pillMin{origin.x + pillX, origin.y + pillY};
                ImVec2 const pillMax{pillMin.x + activePillW, pillMin.y + pillH};

                ImGui::SetCursorPos({pillX, pillY});
                ImGui::InvisibleButton("##compact-compat", {activePillW, pillH});
                bool const hovered = ImGui::IsItemHovered() || ImGui::IsItemActive();
                if (ImGui::IsItemClicked()) {
                    widgets::openAnchoredPopup("##compact-compat-popup");
                }

                drawList->AddRectFilled(
                    pillMin,
                    pillMax,
                    theme::withAlpha(baseColor, hovered ? 76 : 48),
                    pillH * 0.5f
                );
                drawList->AddRect(
                    pillMin,
                    pillMax,
                    theme::withAlpha(baseColor, hovered ? 220 : 165),
                    pillH * 0.5f,
                    0,
                    1.0f
                );
                float const pillTextY = widgets::textYForCentre(pillMin.y + pillH * 0.5f, activePillText->c_str());
                drawList->AddText({pillMin.x + pillPadX, pillTextY}, textCol, activePillText->c_str());

                auto renderCompatDetails = [&] {
                    ImVec4 const colorVec = ImGui::ColorConvertU32ToFloat4(baseColor);
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420.0f * scale);
                    ImGui::TextUnformatted("playback.refactorEditor.compat.tooltipHeader"_tr(compatVer).c_str());
                    ImGui::TextColored(
                        colorVec,
                        "%s",
                        (isUpgrade ? "playback.refactorEditor.compat.tooltipUpgrade"_tr()
                                   : "playback.refactorEditor.compat.tooltipDowngrade"_tr())
                            .c_str()
                    );
                    if (compatReport.hasDrops()) {
                        ImGui::Separator();
                        ImGui::TextWrapped(
                            "%s",
                            "playback.refactorEditor.compat.tooltipBreakdown"_tr(
                                compatReport.droppedFrames,
                                compatReport.droppedPackets,
                                compatReport.droppedBlocks,
                                compatReport.droppedEntities,
                                compatReport.droppedItems
                            )
                                .c_str()
                        );
                    } else {
                        ImGui::TextDisabled("%s", "playback.refactorEditor.compat.tooltipNoDrops"_tr().c_str());
                    }
                    ImGui::PopTextWrapPos();
                };

                if (widgets::beginAnchoredPopup("##compact-compat-popup")) {
                    renderCompatDetails();
                    widgets::endAnchoredPopup();
                } else if (hovered) {
                    ImGui::BeginTooltip();
                    renderCompatDetails();
                    ImGui::EndTooltip();
                }
            }
        }

        editor.mMenuBar.draw(ctx);
        ImGui::End();
    }

    // 5. Context-Aware Viewport Overlays
    bool const hideOverlays   = drawerOpen || exportActive || (popupOpen && !guidesPopupOpen);
    bool const hideActionRail = hideOverlays || timelineExpanded;
    if (hideActionRail) {
        editor.mShellOverlayRect = {};
    }

    // 5a. Slim Floating Glass Action Rail (right edge of viewport, icon-only)
    // Auto-hidden whenever the expanded timeline drawer is open so editing tools are never duplicated.
    float const overlayTopClearance = metrics::control() + std::round(14.0f * scale);
    ImGuiWindowFlags const floatingOverlayFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
        | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;

    if (!hideActionRail) {
        float const margin   = 10.0f * scale;
        float const capPad   = 6.0f * scale;
        float const capGap   = 6.0f * scale;
        float const btnSize  = minHit;
        float const capsuleW = btnSize + capPad * 2.0f;
        float const capsuleH = btnSize * 3.0f + capGap * 2.0f + capPad * 2.0f;

        float const capsuleX = std::max(safeX + margin, safeX + safeW - margin - capsuleW);
        float const vpTop    = viewportY + overlayTopClearance;
        float const vpAvailH = std::max(1.0f, dockY - margin - vpTop);
        float const capsuleY = std::clamp(
            vpTop + (vpAvailH - capsuleH) * 0.5f,
            viewportY + margin,
            std::max(viewportY + margin, dockY - margin - capsuleH)
        );

        ImGui::SetNextWindowPos({capsuleX, capsuleY});
        ImGui::SetNextWindowSize({capsuleW, capsuleH});
        editor.mShellOverlayRect = {
            {capsuleX,            capsuleY           },
            {capsuleX + capsuleW, capsuleY + capsuleH}
        };
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##CompactActionCapsule",
            nullptr,
            floatingOverlayFlags | (popupOpen && !guidesPopupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None)
        );
        ImVec2 const capOrigin = ImGui::GetWindowPos();
        ImDrawList*  capDl     = ImGui::GetWindowDrawList();
        capDl->AddRectFilled(
            capOrigin,
            {capOrigin.x + capsuleW, capOrigin.y + capsuleH},
            theme::withAlpha(theme::kBgPanel, 0xd0),
            14.0f * scale
        );
        capDl->AddRect(
            capOrigin,
            {capOrigin.x + capsuleW, capOrigin.y + capsuleH},
            theme::withAlpha(theme::kBorder, 0xe0),
            14.0f * scale,
            0,
            1.0f
        );

        ImGui::SetCursorPos({capPad, capPad});
        if (touchActionButton(
                "##capsule-split",
                "",
                {btnSize, btnSize},
                {.enabled = ctx.commands.canSplitClipAtPlayhead(), .subtle = true, .pillShape = true},
                scale,
                ICON_SPLIT,
                "playback.refactorEditor.compactShell.splitClip"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.splitClipAtPlayhead();
        }

        ImGui::SetCursorPos({capPad, capPad + (btnSize + capGap) * 1.0f});
        guides::GuideSet const activeGuides = ctx.commands.compositionGuides();
        if (touchActionButton(
                "##capsule-guides",
                "",
                {btnSize, btnSize},
                {.active = activeGuides.any() || guidesPopupOpen, .subtle = true, .pillShape = true},
                scale,
                ICON_GRID,
                "playback.refactorEditor.compactShell.guides"_tr().c_str(),
                allowTooltips
            )) {
            widgets::openAnchoredPopup("##compact-guides-popup");
        }
        if (widgets::beginAnchoredPopup("##compact-guides-popup")) {
            ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
            guides::GuideSet updated = activeGuides;
            ImGui::MenuItem("playback.refactorEditor.viewport.guideThirds"_tr().c_str(), nullptr, &updated.thirds);
            ImGui::MenuItem("playback.refactorEditor.viewport.guideCentre"_tr().c_str(), nullptr, &updated.centre);
            ImGui::MenuItem("playback.refactorEditor.viewport.guideSafe"_tr().c_str(), nullptr, &updated.safe);
            ImGui::PopItemFlag();
            if (!(updated == activeGuides)) {
                ctx.commands.setCompositionGuides(updated);
            }
            widgets::endAnchoredPopup();
        }

        ImGui::SetCursorPos({capPad, capPad + (btnSize + capGap) * 2.0f});
        bool const hasSel = ctx.selection.hasSelection();
        if (touchActionButton(
                "##capsule-delete",
                "",
                {btnSize, btnSize},
                {.enabled = hasSel, .dangerTone = true, .subtle = true, .pillShape = true},
                scale,
                ICON_TRASH,
                "playback.refactorEditor.compactShell.deleteSelection"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.deleteSelection();
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    // 5b. Third-Person Orbit Pad (bottom-left thumb zone when following in 3P)
    if (ctx.tokens.showVirtualJoystick && ctx.state.followingRecordedPlayer && ctx.state.followThirdPerson
        && !drawerOpen && !popupOpen && !exportActive) {
        float const       margin      = 12.0f * scale;
        float const       maxPadByVp  = std::max(64.0f, viewportH * 0.50f);
        float const       upperPad    = std::max(64.0f, std::min(112.0f * dpiScale, maxPadByVp));
        float const       padDiameter = std::clamp(100.0f * dpiScale, 64.0f, upperPad);
        std::string const resetLabel  = "playback.refactorEditor.compactShell.resetOrbit"_tr();
        std::string const padLabel    = "playback.refactorEditor.compactShell.orbitPad"_tr();
        float const       resetH      = std::max(ImGui::GetFrameHeight() + 6.0f * scale, minHit * 0.78f);
        float const       resetW      = std::max(padDiameter, measurePillWidth(resetLabel.c_str(), minHit, ICON_RESET, scale));
        float const       gap         = 6.0f * scale;
        float const       totalW      = std::max(padDiameter, resetW);
        float const       totalH      = padDiameter + gap + resetH;
        float const       padX        = safeX + margin;
        float const       padY        = std::max(viewportY + overlayTopClearance, dockY - margin - totalH);

        ImGui::SetNextWindowPos({padX, padY});
        ImGui::SetNextWindowSize({totalW, totalH});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##CompactOrbitPad", nullptr, floatingOverlayFlags | inputBlock);
        ImVec2 const winOrigin = ImGui::GetWindowPos();
        float const  circleX   = (totalW - padDiameter) * 0.5f;
        ImGui::SetCursorPos({circleX, 0.0f});
        ImVec2 const circleMin{winOrigin.x + circleX, winOrigin.y};
        float const  radius = padDiameter * 0.5f;
        ImVec2 const circleCenter{circleMin.x + radius, circleMin.y + radius};

        ImGui::InvisibleButton("##orbit-drag-pad", {padDiameter, padDiameter});
        bool const active  = ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        bool const hovered = ImGui::IsItemHovered();

        ImVec2 thumbOffset{0.0f, 0.0f};
        if (active) {
            ImVec2 const delta = ImGui::GetIO().MouseDelta;
            if (delta.x != 0.0f || delta.y != 0.0f) {
                ctx.commands.adjustThirdPersonOrbit(delta.x * 0.45f, delta.y * 0.45f, 0.0f);
            }
            ImVec2 const mouse = ImGui::GetIO().MousePos;
            ImVec2       diff{mouse.x - circleCenter.x, mouse.y - circleCenter.y};
            float const  lenSq = diff.x * diff.x + diff.y * diff.y;
            float const  maxR  = radius * 0.58f;
            if (lenSq > maxR * maxR && lenSq > 0.0f) {
                float const inv = maxR / std::sqrt(lenSq);
                diff.x *= inv;
                diff.y *= inv;
            }
            thumbOffset = diff;
        }

        ImDrawList* padDl = ImGui::GetWindowDrawList();
        padDl->AddCircleFilled(circleCenter, radius, theme::withAlpha(theme::kBgPanel, 0xc8), 36);
        padDl->AddCircle(
            circleCenter,
            radius,
            active ? theme::kAccent : hovered ? theme::kButtonBorder : theme::kBorder,
            36,
            1.6f
        );
        padDl->AddCircle(circleCenter, radius * 0.58f, theme::withAlpha(theme::kFineDivider, 0x90), 28, 1.0f);
        padDl->AddLine({circleCenter.x - radius * 0.45f, circleCenter.y}, {circleCenter.x + radius * 0.45f, circleCenter.y}, theme::kFineDivider, 1.0f);
        padDl->AddLine({circleCenter.x, circleCenter.y - radius * 0.45f}, {circleCenter.x, circleCenter.y + radius * 0.45f}, theme::kFineDivider, 1.0f);

        if (!active) {
            ImVec2 const padLabelSize = ImGui::CalcTextSize(padLabel.c_str());
            padDl->AddText(
                {circleCenter.x - padLabelSize.x * 0.5f, circleMin.y + padDiameter - padLabelSize.y - 7.0f * scale},
                theme::kTextDim,
                padLabel.c_str()
            );
        }

        ImVec2 const nubPos{circleCenter.x + thumbOffset.x, circleCenter.y + thumbOffset.y};
        float const  nubR = radius * 0.22f;
        if (active) {
            padDl->AddCircleFilled(nubPos, nubR + 5.5f * scale, theme::withAlpha(theme::kAccent, 0x42), 24);
        }
        padDl->AddCircleFilled(
            nubPos,
            nubR,
            active ? theme::kAccent : theme::withAlpha(theme::kIconActive, 0xc8),
            24
        );
        padDl->AddCircle(nubPos, nubR, theme::withAlpha(theme::kIconHighlight, active ? 0xd0 : 0x60), 24, 1.2f);

        ImGui::SetCursorPos({(totalW - resetW) * 0.5f, padDiameter + gap});
        if (touchActionButton(
                "##orbit-reset",
                resetLabel.c_str(),
                {resetW, resetH},
                {.subtle = true, .pillShape = true},
                scale,
                ICON_RESET
            )) {
            ctx.commands.resetThirdPersonOrbit();
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }

    // 6. Slide-Over Right Inspector Drawer + Dimmed Backdrop Scrim
    if (drawerOpen) {
        float const drawerTop = viewportY;
        float const drawerH   = std::max(1.0f, screenBottomY - drawerTop);
        float const drawerW   = std::floor(layout.drawerWidth);
        float const backdropW = std::max(0.0f, safeW - drawerW);
        if (backdropW > 0.0f) {
            ImGui::SetNextWindowPos({safeX, drawerTop});
            ImGui::SetNextWindowSize({backdropW, drawerH});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##CompactDetailsBackdrop",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | inputBlock
            );
            ImGui::GetWindowDrawList()->AddRectFilled(
                {safeX, drawerTop},
                {safeX + backdropW, drawerTop + drawerH},
                theme::kModalDim
            );
            if (ImGui::InvisibleButton("##compact-drawer-backdrop", {backdropW, drawerH})) {
                ctx.commands.setInspectorDrawerOpen(false);
            }
            ImGui::End();
            ImGui::PopStyleVar();
        }

        ImVec4 drawerBg = ImGui::ColorConvertU32ToFloat4(theme::kBgPanel);
        drawerBg.w      = 0.96f;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, drawerBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        float const drawerX = safeX + safeW - drawerW;
        ImGui::SetNextWindowPos({drawerX, drawerTop});
        ImGui::SetNextWindowSize({drawerW, drawerH});
        ImGui::Begin(
            "##CompactDetailsDrawer",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | inputBlock
        );
        ImGui::GetWindowDrawList()->AddLine(
            {drawerX, drawerTop},
            {drawerX, drawerTop + drawerH},
            theme::kBorder,
            1.0f
        );
        editor.mDetailsPanel.exportPage().setPreviewArea(
            {safeX, viewportY},
            {safeX + safeW, viewportY + viewportH},
            drawerX
        );
        editor.mDetailsPanel.draw(ctx);
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    ImGui::PopStyleVar(2);
}

} // namespace playback::editor::ui
