#include "PropertyControls.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace playback::editor::ui::property {

namespace {

constexpr ImU32 kWhite            = IM_COL32(0xff, 0xff, 0xff, 0xff);
constexpr ImU32 kRecessedBg       = IM_COL32(0x0f, 0x12, 0x17, 0xff);
constexpr ImU32 kChipInactiveBg   = IM_COL32(0x1b, 0x20, 0x29, 0xff);
constexpr ImU32 kSegmentActiveBg  = IM_COL32(0x25, 0x2c, 0x38, 0xff);
constexpr ImU32 kHeaderHoverTint  = IM_COL32(0xff, 0xff, 0xff, 0x09);
constexpr ImU32 kSubtleHoverFill  = IM_COL32(0xff, 0xff, 0xff, 0x14);
constexpr ImU32 kSubtleActiveFill = IM_COL32(0xff, 0xff, 0xff, 0x20);
constexpr ImU32 kThumbShadow      = IM_COL32(0x00, 0x00, 0x00, 0x73);

int               sSectionFrame{-1};
ImDrawList const* sSectionDrawList{nullptr};
int               sSectionIndex{0};

// Padding follows the font, so the inspector keeps its proportions at every UI scale.
float uiScale() { return metrics::scale(); }

float availContentWidth() { return std::max(1.0f, ImGui::GetContentRegionAvail().x); }

ImU32 scaleAlpha(ImU32 color, float factor) {
    int const baseAlpha = static_cast<int>((color >> IM_COL32_A_SHIFT) & 0xffu);
    int const scaled    = static_cast<int>(std::round(static_cast<float>(baseAlpha) * factor));
    return theme::withAlpha(color, std::clamp(scaled, 0, 255));
}

ImU32 applyStyleAlpha(ImU32 color) {
    float const styleAlpha = ImGui::GetStyle().Alpha;
    if (styleAlpha >= 0.999f) return color;
    return scaleAlpha(color, styleAlpha);
}

ImU32 brightenAccent(ImU32 color) {
    auto const mix = [](uint32_t channel) { return static_cast<int>(channel + ((255u - channel) * 42u) / 100u); };
    return IM_COL32(
        mix((color >> IM_COL32_R_SHIFT) & 0xffu),
        mix((color >> IM_COL32_G_SHIFT) & 0xffu),
        mix((color >> IM_COL32_B_SHIFT) & 0xffu),
        0xff
    );
}

std::string_view visibleLabel(char const* label) {
    if (!label || *label == '\0') return {};
    std::string_view const sv(label);
    std::size_t const      sep = sv.find("##");
    return (sep == std::string_view::npos) ? sv : sv.substr(0, sep);
}

// Clips a 1px rounded stroke to the top rim so the specular highlight follows the corner curves cleanly.
void drawTopSpecularHighlight(ImDrawList* dl, ImVec2 minPos, ImVec2 maxPos, float rounding, ImU32 color) {
    if ((color & IM_COL32_A_MASK) == 0u) return;
    float const clipBottom = std::min(maxPos.y, minPos.y + std::max(2.0f, rounding * 0.35f));
    dl->PushClipRect({minPos.x, minPos.y}, {maxPos.x, clipBottom}, true);
    dl->AddRect({minPos.x + 0.5f, minPos.y + 0.5f}, {maxPos.x - 0.5f, maxPos.y - 0.5f}, color, rounding, 0, 1.0f);
    dl->PopClipRect();
}

struct StatusPillLayout {
    ImFont* font{};
    float   fontSize{};
    float   padX{};
    float   padY{};
    ImVec2  textSize{};
    ImVec2  size{};
};

StatusPillLayout measureStatusPill(std::string_view text) {
    float const   scale    = uiScale();
    ImFont* const font     = ImGui::GetFont();
    float const   fontSize = std::max(10.0f, std::round(ImGui::GetFontSize() * 0.84f));
    float const   padX     = 7.0f * scale;
    float const   padY     = 2.5f * scale;
    ImVec2 const  textSize = text.empty()
                               ? ImVec2{0.0f, fontSize}
                               : font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
    ImVec2 const  size{std::ceil(textSize.x + padX * 2.0f), std::ceil(fontSize + padY * 2.0f)};
    return {font, fontSize, padX, padY, textSize, size};
}

core::ui::Rgba8 rgbaFromImU32(ImU32 color) noexcept {
    return core::ui::Rgba8{
        static_cast<uint8_t>((color >> IM_COL32_R_SHIFT) & 0xffu),
        static_cast<uint8_t>((color >> IM_COL32_G_SHIFT) & 0xffu),
        static_cast<uint8_t>((color >> IM_COL32_B_SHIFT) & 0xffu),
        static_cast<uint8_t>((color >> IM_COL32_A_SHIFT) & 0xffu),
    };
}

template <typename MeasureFn>
std::string ellipsizeWithMeasure(std::string_view text, float maxWidth, MeasureFn&& measure) {
    if (measure(text) <= maxWidth) return std::string(text);
    constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
    std::size_t                end       = text.size();
    while (end > 0) {
        do {
            --end;
        } while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80);
        std::string out(text.substr(0, end));
        while (!out.empty() && out.back() == ' ') out.pop_back();
        out += kEllipsis;
        if (measure(out) <= maxWidth) return out;
    }
    return std::string(kEllipsis);
}

std::string ellipsizeToFontWidth(ImFont* font, float fontSize, std::string_view text, float maxWidth) {
    return ellipsizeWithMeasure(text, maxWidth, [font, fontSize](std::string_view s) {
        return font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, s.data(), s.data() + s.size()).x;
    });
}

// Cuts text to whole UTF-8 characters that fit maxWidth together with a trailing "…".
std::string ellipsizeToWidth(std::string_view text, float maxWidth) {
    return ellipsizeWithMeasure(text, maxWidth, [](std::string_view s) {
        return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x;
    });
}

void drawStatusPill(
    ImDrawList*      drawList,
    ImVec2           minPos,
    std::string_view text,
    ImU32            accentColor,
    float            maxWidth = -1.0f
) {
    if (text.empty()) return;
    StatusPillLayout const layout = measureStatusPill(text);
    float const  width    = (maxWidth > 0.0f) ? std::min(layout.size.x, std::max(1.0f, maxWidth)) : layout.size.x;
    float const  height   = layout.size.y;
    ImVec2 const maxPos   = {minPos.x + width, minPos.y + height};
    float const  rounding = height * 0.5f;

    playback::ui::paintSurface(
        drawList,
        core::ui::RectF{minPos.x, minPos.y, width, height},
        rgbaFromImU32(applyStyleAlpha(theme::withAlpha(accentColor, 0x24))),
        rounding,
        rgbaFromImU32(applyStyleAlpha(theme::withAlpha(accentColor, 0x38))),
        1.0f
    );

    float const       maxTextW = std::max(1.0f, width - layout.padX * 2.0f);
    std::string const shown    = (layout.textSize.x > maxTextW + 0.5f)
                                   ? ellipsizeToFontWidth(layout.font, layout.fontSize, text, maxTextW)
                                   : std::string(text);

    float const textLeft  = minPos.x + layout.padX;
    float const textRight = std::max(textLeft + 1.0f, maxPos.x - layout.padX);
    float const textY     = minPos.y + std::floor((height - layout.textSize.y) * 0.5f);
    drawList->PushClipRect({textLeft, minPos.y}, {textRight, maxPos.y}, true);
    drawList->AddText(
        layout.font,
        layout.fontSize,
        {textLeft, textY},
        applyStyleAlpha(brightenAccent(accentColor)),
        shown.data(),
        shown.data() + shown.size()
    );
    drawList->PopClipRect();
}

void drawSwitchControl(ImDrawList* drawList, ImVec2 minPos, ImVec2 size, bool value, bool hovered, bool disabled) {
    float const  scale    = uiScale();
    float const  rounding = size.y * 0.5f;
    ImVec2 const maxPos   = {minPos.x + size.x, minPos.y + size.y};

    ImU32 trackFill   = value ? (hovered && !disabled ? theme::kButtonPrimaryHover : theme::kAccent)
                              : (hovered && !disabled ? theme::kSurfaceHover : theme::kSurfaceInteractive);
    ImU32 trackBorder = value ? theme::withAlpha(kWhite, 0x22) : theme::kBorder;
    ImU32 knobColor   = value ? kWhite : theme::kTextSecondary;
    if (disabled) {
        trackFill   = scaleAlpha(trackFill, 0.42f);
        trackBorder = scaleAlpha(trackBorder, 0.42f);
        knobColor   = scaleAlpha(knobColor, 0.48f);
    }

    drawList->AddRectFilled(minPos, maxPos, applyStyleAlpha(trackFill), rounding);
    drawList->AddRect(minPos, maxPos, applyStyleAlpha(trackBorder), rounding, 0, 1.0f);

    float const pad   = 2.0f * scale;
    float const knobR = std::max(2.0f, (size.y - pad * 2.0f) * 0.5f);
    float const knobX = value ? (maxPos.x - pad - knobR) : (minPos.x + pad + knobR);
    float const knobY = minPos.y + size.y * 0.5f;
    drawList->AddCircleFilled({knobX, knobY}, knobR, applyStyleAlpha(knobColor), 16);
}

void drawChevron(ImDrawList* drawList, ImVec2 center, float radius, bool open, ImU32 color, float thickness) {
    std::array<ImVec2, 3> pts{};
    if (open) {
        pts = {
            ImVec2{center.x - radius, center.y - radius * 0.45f},
            ImVec2{center.x,          center.y + radius * 0.55f},
            ImVec2{center.x + radius, center.y - radius * 0.45f},
        };
    } else {
        pts = {
            ImVec2{center.x - radius * 0.45f, center.y - radius},
            ImVec2{center.x + radius * 0.55f, center.y         },
            ImVec2{center.x - radius * 0.45f, center.y + radius},
        };
    }
    drawList->AddPolyline(pts.data(), static_cast<int>(pts.size()), color, ImDrawFlags_None, thickness);
}

playback::ui::ButtonVariant mapButtonVariant(ButtonVariant variant) noexcept {
    switch (variant) {
    case ButtonVariant::Primary:
        return playback::ui::ButtonVariant::Primary;
    case ButtonVariant::Warning:
        return playback::ui::ButtonVariant::Warning;
    case ButtonVariant::Danger:
        return playback::ui::ButtonVariant::Danger;
    case ButtonVariant::Subtle:
        return playback::ui::ButtonVariant::Ghost;
    case ButtonVariant::Secondary:
    default:
        return playback::ui::ButtonVariant::Secondary;
    }
}

float measureStyledButtonNeedWidth(char const* label, char const* icon) {
    float const            scale   = uiScale();
    std::string_view const vis     = visibleLabel(label);
    bool const             hasIcon = (icon && *icon != '\0');
    bool const             hasText = !vis.empty();
    float const            padX    = 10.0f * scale;
    float const            iconW   = hasIcon ? widgets::iconGlyphSize() : 0.0f;
    float const            textW   = hasText ? ImGui::CalcTextSize(vis.data(), vis.data() + vis.size()).x : 0.0f;
    float const            gap     = (hasIcon && hasText) ? (6.0f * scale) : 0.0f;
    return padX * 2.0f + iconW + gap + textW;
}

bool drawStyledButton(
    char const*   label,
    char const*   icon,
    float         width,
    bool          enabled,
    ButtonVariant variant,
    char const*   tooltip
) {
    float const       resolvedWidth = (width < 0.0f) ? availContentWidth() : std::max(1.0f, width);
    char const* const btnId         = (label && *label != '\0') ? label : ((icon && *icon != '\0') ? icon : "##btn");

    playback::ui::ButtonProps props{};
    props.label            = visibleLabel(label);
    props.icon             = icon;
    props.variant          = mapButtonVariant(variant);
    props.shape            = core::ui::ShapeRole::Sm;
    props.enabled          = enabled;
    props.explicitWidthPx  = resolvedWidth;
    props.explicitHeightPx = metrics::control();
    props.tooltip          = tooltip;
    return playback::ui::button(btnId, props);
}

} // namespace

void beginInspector(std::string_view title, std::string_view objectName) {
    beginInspector(title, objectName, InspectorHeaderOptions{});
}

void beginInspector(std::string_view title, std::string_view subtitle, InspectorHeaderOptions const& options) {
    float const  scale     = uiScale();
    bool const   isTouch   = metrics::activeUiMetrics().isTouch();
    float const  fontSize  = ImGui::GetFontSize();
    float const  padY      = 7.0f * scale;
    float const  minSlotH  = options.renderRightSlot ? (metrics::iconButton() + 8.0f * scale) : 0.0f;
    float const  textRow1H = std::round(fontSize + padY * 2.0f);
    float const  width     = availContentWidth();
    ImVec2 const origin    = ImGui::GetCursorScreenPos();
    auto*        drawList = ImGui::GetWindowDrawList();

    sSectionFrame    = ImGui::GetFrameCount();
    sSectionDrawList = drawList;
    sSectionIndex    = 0;

    float const textX    = origin.x + 2.0f * scale;
    float const maxRight = origin.x + width;
    float const bold     = 1.0f;

    float const reservedW = options.renderRightSlot
                              ? (options.rightSlotWidth > 0.0f ? options.rightSlotWidth : metrics::iconButton())
                              : 0.0f;
    float const estSlotX  = std::max(textX + 24.0f * scale, maxRight - reservedW);
    float const estTextRight =
        options.renderRightSlot ? std::max(textX + 1.0f, estSlotX - 6.0f * scale) : std::max(textX + 1.0f, maxRight);
    float const inlineAvail = std::max(1.0f, estTextRight - textX);

    float const            titleW = ImGui::CalcTextSize(title.data(), title.data() + title.size()).x + bold;
    StatusPillLayout const pillLayout =
        !options.badgeText.empty() ? measureStatusPill(options.badgeText) : StatusPillLayout{};
    float const subW =
        !subtitle.empty() ? ImGui::CalcTextSize(subtitle.data(), subtitle.data() + subtitle.size()).x : 0.0f;

    float neededInline = titleW;
    if (!options.badgeText.empty()) neededInline += 8.0f * scale + pillLayout.size.x;
    if (!subtitle.empty()) neededInline += (options.badgeText.empty() ? 8.0f : 6.0f) * scale + subW;
    bool const hasMeta  = !options.badgeText.empty() || !subtitle.empty();
    bool const wrapMeta = hasMeta && (neededInline > inlineAvail + 0.5f);

    bool const  touchWrap   = isTouch && wrapMeta;
    float const row1H       = touchWrap ? textRow1H : std::max(textRow1H, std::round(minSlotH));
    float const row2Overlap = std::round(2.0f * scale);
    float const row2Y       = origin.y + row1H - row2Overlap;
    float const row2H       = wrapMeta ? (std::max(pillLayout.size.y, fontSize) + std::round(6.0f * scale)) : 0.0f;
    float const totalHeight =
        touchWrap
            ? std::max(row1H + row2H - row2Overlap, options.renderRightSlot ? std::round(metrics::iconButton()) : 0.0f)
            : (wrapMeta ? (row1H + row2H - row2Overlap) : row1H);
    ImVec2 const maximum = {maxRight, origin.y + totalHeight};

    ImGui::Dummy({width, totalHeight});

    float textRight = std::max(textX + 1.0f, maximum.x);
    if (options.renderRightSlot) {
        float const slotX = std::max(textX + 24.0f * scale, maximum.x - reservedW);
        float const slotY = origin.y + std::floor(((touchWrap ? totalHeight : row1H) - metrics::iconButton()) * 0.5f);
        ImGui::SetCursorScreenPos({slotX, slotY});
        ImGui::PushID("##InspectorHeaderRight");
        ImGui::BeginGroup();
        options.renderRightSlot();
        ImGui::Dummy({0.0f, 0.0f});
        ImGui::EndGroup();
        ImGui::PopID();
        textRight = std::max(textX + 1.0f, ImGui::GetItemRectMin().x - 6.0f * scale);
    }

    auto const drawSubtitle = [&](float subX, float subMaxRight, float centerY) {
        float const availSubW = subMaxRight - subX;
        if (subtitle.empty() || availSubW < 24.0f * scale) return;
        std::string const shown = ellipsizeToWidth(subtitle, availSubW);
        float const       subY  = widgets::textYForCentre(centerY, shown.c_str());
        drawList->AddText({subX, subY}, applyStyleAlpha(theme::kTextDim), shown.c_str());
        // Compare the text: a cut can keep the byte count ("NVENC" and "NV" plus an ellipsis are both five bytes).
        if (shown != subtitle && ImGui::IsWindowHovered()
            && ImGui::IsMouseHoveringRect({subX, subY}, {subMaxRight, subY + fontSize})) {
            // Below the header line and inside the inspector, so it does not cover the side rail.
            float const left = ImGui::GetWindowPos().x + 4.0f * scale;
            widgets::hoverTooltipBelow(
                std::string(subtitle).c_str(),
                subX,
                subY + fontSize + 4.0f * scale,
                left,
                ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 4.0f * scale
            );
        }
    };

    ImU32 const titleCol = applyStyleAlpha(theme::kText);
    if (!wrapMeta) {
        // One unframed line: bold title, then the badge and the dim subtitle.
        std::string const titleStr(title);
        float const       textY = widgets::textYForCentre(origin.y + row1H * 0.5f, titleStr.c_str());
        drawList->PushClipRect({textX, origin.y}, {textRight, maximum.y}, true);
        drawList->AddText({textX, textY}, titleCol, title.data(), title.data() + title.size());
        drawList->AddText({textX + bold, textY}, titleCol, title.data(), title.data() + title.size());

        float x = textX + titleW + 8.0f * scale;
        if (!options.badgeText.empty() && x < textRight) {
            float const maxPillW = std::max(1.0f, textRight - x);
            float const pillW    = std::min(pillLayout.size.x, maxPillW);
            float const pillY    = origin.y + std::floor((row1H - pillLayout.size.y) * 0.5f);
            drawStatusPill(drawList, {x, pillY}, options.badgeText, options.badgeColor, maxPillW);
            x += pillW + 6.0f * scale;
        }
        drawSubtitle(x, textRight, origin.y + row1H * 0.5f);
        drawList->PopClipRect();
    } else {
        float const       row1Avail  = std::max(1.0f, textRight - textX);
        std::string const shownTitle = (titleW > row1Avail + 0.5f)
                                         ? ellipsizeToWidth(title, std::max(1.0f, row1Avail - bold))
                                         : std::string(title);
        float const       textY      = widgets::textYForCentre(origin.y + row1H * 0.5f, shownTitle.c_str());
        drawList->PushClipRect({textX, origin.y}, {textRight, origin.y + row1H}, true);
        drawList->AddText({textX, textY}, titleCol, shownTitle.data(), shownTitle.data() + shownTitle.size());
        drawList->AddText({textX + bold, textY}, titleCol, shownTitle.data(), shownTitle.data() + shownTitle.size());
        drawList->PopClipRect();

        float const row2CenterY = row2Y + row2H * 0.5f;
        float const row2Right   = (touchWrap && options.renderRightSlot) ? textRight : maximum.x;
        float       x           = textX;
        drawList->PushClipRect({textX, row2Y}, {row2Right, maximum.y}, true);
        if (!options.badgeText.empty()) {
            float const maxPillW = std::max(1.0f, row2Right - textX);
            float const pillW    = std::min(pillLayout.size.x, maxPillW);
            float const pillY    = std::floor(row2CenterY - pillLayout.size.y * 0.5f);
            drawStatusPill(drawList, {x, pillY}, options.badgeText, options.badgeColor, maxPillW);
            x += pillW + 6.0f * scale;
        }
        drawSubtitle(x, row2Right, row2CenterY);
        drawList->PopClipRect();
    }

    float const ruleY = std::round(maximum.y) + 0.5f;
    drawList->AddLine({origin.x, ruleY}, {maximum.x, ruleY}, applyStyleAlpha(theme::kBorderSubtle), 1.0f);

    ImGui::SetCursorScreenPos({origin.x, maximum.y});
    ImGui::Dummy({width, std::max(0.0f, 6.0f * scale - ImGui::GetStyle().ItemSpacing.y)});
}

bool switchRow(char const* id, std::string_view label, bool value, bool enabled, float height) {
    float const  scale  = uiScale();
    float const  h      = height > 0.0f ? height : metrics::propertyRow();
    float const  width  = std::round(30.0f * scale);
    float const  knobH  = std::round(16.0f * scale);
    ImVec2 const rowMin = ImGui::GetCursorScreenPos();
    float const  rowW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {rowW, h}) && enabled;
    bool const hovered = enabled && ImGui::IsItemHovered();
    ImGui::EndDisabled();

    auto* const       dl = ImGui::GetWindowDrawList();
    ImVec2 const switchMin{rowMin.x + rowW - width, std::round(rowMin.y + (h - knobH) * 0.5f)};
    std::string const labelStr(label);
    float const       textY   = widgets::textYForCentre(rowMin.y + h * 0.5f, labelStr.c_str());
    ImU32 const       textCol = enabled ? theme::kText : scaleAlpha(theme::kText, 0.42f);
    dl->PushClipRect(rowMin, {switchMin.x - 6.0f * scale, rowMin.y + h}, true);
    dl->AddText({rowMin.x, textY}, applyStyleAlpha(textCol), label.data(), label.data() + label.size());
    dl->PopClipRect();
    drawSwitchControl(dl, switchMin, {width, knobH}, value, hovered, !enabled);
    return clicked;
}

float inspectorHeaderIconSlotWidth(int buttonCount) {
    if (buttonCount <= 0) return 0.0f;
    return static_cast<float>(buttonCount) * metrics::iconButton()
         + static_cast<float>(buttonCount - 1) * ImGui::GetStyle().ItemSpacing.x;
}

void drawCardHeader(ImDrawList* drawList, ImVec2 cardMin, float cardMaxX, CardHeaderLook const& look) {
    float const scale      = uiScale();
    float const padX       = look.inChild ? (10.0f * scale) : (4.0f * scale);
    float const headerH    = metrics::cardHeader();
    float const headerMaxY = cardMin.y + headerH;

    // Subtle elevated surface tint only on hover; no heavy boxed header bar.
    if (look.hovered) {
        float const insetY = 2.0f * scale;
        drawList->AddRectFilled(
            {cardMin.x, cardMin.y + insetY},
            {cardMaxX, headerMaxY - insetY},
            applyStyleAlpha(kHeaderHoverTint),
            6.0f * scale
        );
    }

    float titleX = cardMin.x + padX;
    if (look.collapsible) {
        drawChevron(
            drawList,
            {cardMin.x + padX + 4.0f * scale, cardMin.y + headerH * 0.5f},
            3.0f * scale,
            look.open,
            applyStyleAlpha(look.hovered ? theme::kText : theme::kTextDim),
            std::max(1.3f, 1.4f * scale)
        );
        titleX += 14.0f * scale;
    }

    // The editor loads a single weight, so the title gets its weight from a second pass one pixel to the right.
    char const* const title    = look.title ? look.title : "";
    float const       bold     = 1.0f;
    float const       clipR    = std::max(titleX + 1.0f, look.rightX);
    float const       textY    = widgets::textYForCentre(cardMin.y + headerH * 0.5f, title);
    ImU32 const       titleCol = applyStyleAlpha(theme::kText);
    drawList->PushClipRect({titleX, cardMin.y}, {clipR, headerMaxY}, true);
    drawList->AddText({titleX, textY}, titleCol, title);
    drawList->AddText({titleX + bold, textY}, titleCol, title);
    if (!look.badge.empty()) {
        auto const width = [](std::string_view text) {
            return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
        };
        float const      badgeX = titleX + ImGui::CalcTextSize(title).x + bold + 7.0f * scale;
        float const      room   = clipR - badgeX;
        std::string_view badge  = look.badge;
        if (width(badge) > room && !look.badgeCompact.empty()) badge = look.badgeCompact;
        if (width(badge) <= room) {
            drawList
                ->AddText({badgeX, textY}, applyStyleAlpha(theme::kTextDim), badge.data(), badge.data() + badge.size());
        }
    }
    drawList->PopClipRect();
}

bool beginCard(char const* id, char const* title, CardOptions const& options) {
    char const* const safeId    = (id && *id != '\0') ? id : "##card";
    char const* const safeTitle = title ? title : "";
    if (options.toggleChanged) *options.toggleChanged = false;

    float const scale    = uiScale();
    float const fontSize = ImGui::GetFontSize();
    float const padX     = 4.0f * scale;
    float const headerH  = metrics::cardHeader();
    float const availW   = availContentWidth();
    auto* const drawList = ImGui::GetWindowDrawList();

    int const frame = ImGui::GetFrameCount();
    if (frame != sSectionFrame || drawList != sSectionDrawList) {
        sSectionFrame    = frame;
        sSectionDrawList = drawList;
        sSectionIndex    = 0;
    }
    bool const isFirstSection = (sSectionIndex == 0);
    ++sSectionIndex;

    if (!isFirstSection) {
        ImVec2 const rulePos = ImGui::GetCursorScreenPos();
        float const  ruleY   = std::round(rulePos.y) + 0.5f;
        drawList->AddLine({rulePos.x, ruleY}, {rulePos.x + availW, ruleY}, applyStyleAlpha(theme::kBorderSubtle), 1.0f);
        ImGui::SetCursorScreenPos({rulePos.x, rulePos.y + std::round(4.0f * scale)});
    }

    ImGui::PushID(safeId);
    ImGuiID const stateId = ImGui::GetID("##card_open");
    ImGuiStorage* storage = ImGui::GetStateStorage();
    bool          open    = options.collapsible ? storage->GetBool(stateId, options.defaultOpen) : true;

    ImVec2 const cardMin    = ImGui::GetCursorScreenPos();
    float const  cardMaxX   = cardMin.x + availW;
    float const  headerMaxY = cardMin.y + headerH;

    float const switchW       = std::round(fontSize * 1.9f);
    float const switchH       = std::round(fontSize * 1.05f);
    float       rightX        = cardMaxX - padX;
    float       toggleHitMinX = cardMaxX;
    ImVec2      switchMin{};
    if (options.toggleValue) {
        switchMin     = {rightX - switchW, cardMin.y + std::floor((headerH - switchH) * 0.5f)};
        toggleHitMinX = std::min(cardMaxX, switchMin.x - 4.0f * scale);
        rightX        = switchMin.x - 8.0f * scale;
    }

    float const headerBtnW    = std::max(1.0f, toggleHitMinX - cardMin.x);
    bool        headerHovered = false;
    if (options.collapsible) {
        auto const headerRes =
            playback::ui::interact("##card_header", core::ui::RectF{cardMin.x, cardMin.y, headerBtnW, headerH});
        if (headerRes.clicked) {
            open = !open;
            storage->SetBool(stateId, open);
        }
        headerHovered = headerRes.hovered;
    } else {
        ImGui::SetCursorScreenPos(cardMin);
        ImGui::Dummy({headerBtnW, headerH});
    }

    bool toggleHovered = false;
    if (options.toggleValue) {
        playback::ui::InteractionOptions toggleOpts{};
        toggleOpts.enabled   = !options.toggleDisabled;
        auto const toggleRes = playback::ui::interact(
            "##card_toggle",
            core::ui::RectF{toggleHitMinX, cardMin.y, std::max(1.0f, cardMaxX - toggleHitMinX), headerH},
            toggleOpts
        );
        if (toggleRes.clicked) {
            *options.toggleValue = !(*options.toggleValue);
            if (options.toggleChanged) *options.toggleChanged = true;
        }
        toggleHovered = toggleRes.hovered;
    }

    CardHeaderLook look{};
    look.title       = safeTitle;
    look.badge       = options.badgeText ? std::string_view(options.badgeText) : std::string_view{};
    look.rightX      = rightX;
    look.collapsible = options.collapsible;
    look.open        = open;
    look.hovered     = headerHovered;
    look.inChild     = false;
    drawCardHeader(drawList, cardMin, cardMaxX, look);

    if (options.toggleValue) {
        drawSwitchControl(
            drawList,
            switchMin,
            {switchW, switchH},
            *options.toggleValue,
            toggleHovered,
            options.toggleDisabled
        );
    }

    ImGui::SetCursorScreenPos({cardMin.x, headerMaxY});
    if (!open) {
        ImGui::Dummy({availW, std::max(0.0f, 4.0f * scale - ImGui::GetStyle().ItemSpacing.y)});
        ImGui::PopID();
        return false;
    }

    ImGui::Dummy({availW, std::max(0.0f, 6.0f * scale - ImGui::GetStyle().ItemSpacing.y)});
    ImGui::PushItemWidth(-FLT_MIN);
    return true;
}

void endCard() {
    ImGui::PopItemWidth();
    ImGui::PopID();
    float const scale = uiScale();
    ImGui::Dummy({0.0f, std::max(0.0f, 13.0f * scale - ImGui::GetStyle().ItemSpacing.y * 2.0f)});
}

void statusPill(char const* text, ImU32 accentColor, bool rightAligned) {
    if (!text || *text == '\0') return;
    StatusPillLayout const layout = measureStatusPill(text);
    float const            availW = availContentWidth();
    float const            pillW  = std::min(layout.size.x, availW);
    if (rightAligned && availW > pillW) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - pillW));
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    drawStatusPill(ImGui::GetWindowDrawList(), origin, text, accentColor, availW);
    ImGui::Dummy({pillW, layout.size.y});
}

bool triStateCheckbox(char const* label, TriState state, char const* mixedHint) {
    float const scale     = uiScale();
    float const rowRightX = ImGui::GetCursorScreenPos().x + availContentWidth();
    bool        checked   = (state == TriState::On);
    bool        clicked   = false;

    if (state == TriState::Mixed) {
        clicked               = ImGui::Checkbox(label, &checked);
        float const  squareSz = ImGui::GetFrameHeight();
        ImVec2 const boxMin   = ImGui::GetItemRectMin();
        ImVec2 const boxMax   = {boxMin.x + squareSz, boxMin.y + squareSz};
        auto* const  drawList = ImGui::GetWindowDrawList();

        float const pad       = std::max(3.5f, squareSz * 0.24f);
        float const thickness = std::max(2.0f, std::round(squareSz * 0.14f));
        float const midY      = boxMin.y + squareSz * 0.5f;
        drawList
            ->AddRect(boxMin, boxMax, theme::withAlpha(theme::kAccent, 0x88), theme::kFrameRounding * scale, 0, 1.0f);
        drawList->AddRectFilled(
            {boxMin.x + pad, midY - thickness * 0.5f},
            {boxMax.x - pad, midY + thickness * 0.5f},
            ImGui::GetColorU32(ImGuiCol_CheckMark),
            thickness * 0.5f
        );

        if (mixedHint && *mixedHint != '\0') {
            StatusPillLayout const pillLayout = measureStatusPill(mixedHint);
            float const            itemEndX   = ImGui::GetItemRectMax().x;
            float const            remaining  = rowRightX - itemEndX - 6.0f * scale;
            if (remaining >= 24.0f * scale) {
                float const  pillW = std::min(pillLayout.size.x, remaining);
                ImVec2 const pillPos{rowRightX - pillW, boxMin.y + std::floor((squareSz - pillLayout.size.y) * 0.5f)};
                drawStatusPill(drawList, pillPos, mixedHint, theme::kTextDim, remaining);
            }
        }
    } else {
        clicked = ImGui::Checkbox(label, &checked);
    }
    return clicked;
}

void beginDangerFooter() {
    float const scale = uiScale();
    ImGui::Dummy({0.0f, 6.0f * scale});
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    float const  width  = availContentWidth();
    float const  ruleY  = std::round(origin.y) + 0.5f;
    ImGui::GetWindowDrawList()
        ->AddLine({origin.x, ruleY}, {origin.x + width, ruleY}, applyStyleAlpha(theme::kBorderSubtle), 1.0f);
    ImGui::Dummy({0.0f, 8.0f * scale});
    ImGui::PushID("##DangerFooter");
}

void endDangerFooter() {
    ImGui::PopID();
    ImGui::Dummy({0.0f, 4.0f * uiScale()});
}

bool beginSection(char const* label, bool defaultOpen) {
    char const* const safeLabel = label ? label : "";
    float const       scale     = uiScale();
    float const       availW    = availContentWidth();
    float const       headerH   = metrics::cardHeader();
    auto* const       drawList  = ImGui::GetWindowDrawList();

    ImGui::PushID(safeLabel);
    ImGuiID const stateId = ImGui::GetID("##section_open");
    ImGuiStorage* storage = ImGui::GetStateStorage();
    bool          open    = storage->GetBool(stateId, defaultOpen);

    ImVec2 const origin = ImGui::GetCursorScreenPos();
    float const  maxX   = origin.x + availW;
    float const  maxY   = origin.y + headerH;

    if (ImGui::InvisibleButton("##section_header", {availW, headerH})) {
        open = !open;
        storage->SetBool(stateId, open);
    }
    bool const hovered = ImGui::IsItemHovered();

    CardHeaderLook look{};
    look.title       = safeLabel;
    look.rightX      = maxX - 4.0f * scale;
    look.collapsible = true;
    look.open        = open;
    look.hovered     = hovered;
    look.inChild     = false;
    drawCardHeader(drawList, origin, maxX, look);

    ImGui::SetCursorScreenPos({origin.x, maxY});
    if (!open) {
        ImGui::Dummy({availW, std::max(0.0f, 4.0f * scale - ImGui::GetStyle().ItemSpacing.y)});
        ImGui::PopID();
        return false;
    }

    ImGui::Dummy({availW, std::max(0.0f, 6.0f * scale - ImGui::GetStyle().ItemSpacing.y)});
    return true;
}

void endSection() {
    ImGui::PopID();
    float const scale = uiScale();
    ImGui::Dummy({0.0f, std::max(0.0f, 12.0f * scale - ImGui::GetStyle().ItemSpacing.y * 2.0f)});
}

void textRow(char const* label, char const* value) {
    char const* const safeLabel  = label ? label : "";
    char const* const safeValue  = value ? value : "";
    float const       scale      = uiScale();
    float const       fontSize   = ImGui::GetFontSize();
    float const       width      = availContentWidth();
    float const       minGap     = 12.0f * scale;
    float const       labelW     = ImGui::CalcTextSize(safeLabel).x;
    float const       valueW     = ImGui::CalcTextSize(safeValue).x;
    bool const        hasNewline = (std::string_view(safeValue).find('\n') != std::string_view::npos);

    if (!hasNewline && labelW + minGap + valueW <= width) {
        float const  rowH   = std::max(std::round(fontSize + 6.0f * scale), 22.0f * scale);
        ImVec2 const origin = ImGui::GetCursorScreenPos();
        auto* const  dl     = ImGui::GetWindowDrawList();
        float const  midY   = origin.y + rowH * 0.5f;
        float const  labelY = widgets::textYForCentre(midY, safeLabel);
        float const  valueY = widgets::textYForCentre(midY, safeValue);
        dl->AddText({origin.x, labelY}, applyStyleAlpha(theme::kTextDim), safeLabel);
        dl->AddText({std::round(origin.x + width - valueW), valueY}, applyStyleAlpha(theme::kText), safeValue);
        ImGui::Dummy({width, rowH});
        return;
    }

    float const startX     = ImGui::GetCursorPosX();
    float const labelWidth = std::clamp(width * 0.36f, 64.0f * scale, 136.0f * scale);
    float const textEndX   = startX + labelW + 10.0f * scale;
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kTextDim);
    ImGui::TextUnformatted(safeLabel);
    ImGui::PopStyleColor();
    ImGui::SameLine(std::max(startX + labelWidth, textEndX));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
    ImGui::PushTextWrapPos(startX + width);
    ImGui::TextUnformatted(safeValue);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

void formattedRow(std::string_view text) {
    constexpr std::string_view kFullwidthColon = "\xEF\xBC\x9A";
    size_t const               fwPos           = text.find(kFullwidthColon);
    size_t const               asciiPos        = text.find(':');
    size_t                     splitPos        = std::string_view::npos;
    size_t                     sepLen          = 0;
    if (fwPos != std::string_view::npos && (asciiPos == std::string_view::npos || fwPos < asciiPos)) {
        splitPos = fwPos;
        sepLen   = kFullwidthColon.size();
    } else if (asciiPos != std::string_view::npos) {
        splitPos = asciiPos;
        sepLen   = 1;
    }
    if (splitPos == std::string_view::npos) {
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
        return;
    }
    std::string label(text.substr(0, splitPos));
    std::string value(text.substr(splitPos + sepLen));
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
    textRow(label.c_str(), value.c_str());
}

void separator() {
    float const  scale  = uiScale();
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    float const  width  = availContentWidth();
    float const  ruleY  = std::round(origin.y + 1.0f * scale) + 0.5f;
    ImGui::GetWindowDrawList()
        ->AddLine({origin.x, ruleY}, {origin.x + width, ruleY}, applyStyleAlpha(theme::kBorderSubtle), 1.0f);
    ImGui::Dummy({width, std::max(1.0f, std::round(2.0f * scale))});
}

bool actionButton(char const* label, bool enabled, ButtonVariant variant, char const* icon, char const* tooltip) {
    return drawStyledButton(label, icon, -1.0f, enabled, variant, tooltip);
}

int actionButtonPair(ActionButtonSpec const& first, ActionButtonSpec const& second) {
    float const scale      = uiScale();
    float const gap        = 6.0f * scale;
    float const availW     = availContentWidth();
    float const halfW      = (availW - gap) * 0.5f;
    float const firstNeed  = measureStyledButtonNeedWidth(first.label, first.icon);
    float const secondNeed = measureStyledButtonNeedWidth(second.label, second.icon);

    int clicked = -1;
    if (firstNeed <= halfW && secondNeed <= halfW) {
        if (drawStyledButton(first.label, first.icon, std::floor(halfW), first.enabled, first.variant, first.tooltip)) {
            clicked = 0;
        }
        ImGui::SameLine(0.0f, gap);
        if (drawStyledButton(second.label, second.icon, -1.0f, second.enabled, second.variant, second.tooltip)) {
            clicked = 1;
        }
    } else {
        if (drawStyledButton(first.label, first.icon, -1.0f, first.enabled, first.variant, first.tooltip)) {
            clicked = 0;
        }
        if (drawStyledButton(second.label, second.icon, -1.0f, second.enabled, second.variant, second.tooltip)) {
            clicked = 1;
        }
    }
    return clicked;
}

bool choiceChip(char const* label, bool active, float width, ImU32 accent) {
    float const scale = uiScale();
    float const height =
        metrics::activeUiMetrics().isTouch() ? metrics::control() : std::round(ImGui::GetFontSize() + 10.0f * scale);
    float const       resolvedW = (width < 0.0f) ? availContentWidth() : std::max(1.0f, width);
    float const       rounding  = theme::kButtonRounding * scale;
    ImVec2 const      origin    = ImGui::GetCursorScreenPos();
    ImVec2 const      maxPos    = {origin.x + resolvedW, origin.y + height};
    char const* const chipId    = (label && *label != '\0') ? label : "##chip";

    bool const clicked = ImGui::InvisibleButton(chipId, {resolvedW, height});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();

    ImU32 fill{};
    ImU32 border{};
    ImU32 textCol{};
    if (active) {
        fill    = held ? theme::withAlpha(accent, 0x48)
                       : (hovered ? theme::withAlpha(accent, 0x3a) : theme::withAlpha(accent, 0x2c));
        border  = held ? accent : (hovered ? theme::withAlpha(accent, 0xa8) : theme::withAlpha(accent, 0x80));
        textCol = kWhite;
    } else {
        fill    = held ? theme::kSurfaceActive : (hovered ? theme::kSurfaceHover : kChipInactiveBg);
        border  = held ? theme::kBorderStrong : (hovered ? theme::kBorder : theme::kBorderSubtle);
        textCol = (hovered || held) ? theme::kText : theme::kTextSecondary;
    }

    auto* const dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(origin, maxPos, applyStyleAlpha(fill), rounding);
    dl->AddRect(origin, maxPos, applyStyleAlpha(border), rounding, 0, 1.0f);

    std::string_view const vis = visibleLabel(label);
    if (!vis.empty()) {
        float const       padX  = 6.0f * scale;
        float const       clipL = origin.x + padX;
        float const       clipR = std::max(clipL + 1.0f, maxPos.x - padX);
        std::string const shown = ellipsizeToWidth(vis, std::max(1.0f, clipR - clipL));
        float const       textW = ImGui::CalcTextSize(shown.c_str()).x;
        float const       textX = std::max(clipL, std::round(origin.x + (resolvedW - textW) * 0.5f));
        float const       textY = widgets::textYForCentre(origin.y + height * 0.5f, shown.c_str());
        dl->PushClipRect({clipL, origin.y}, {clipR, maxPos.y}, true);
        dl->AddText({textX, textY}, applyStyleAlpha(textCol), shown.c_str());
        dl->PopClipRect();
    }
    return clicked;
}

int segmentedControl(char const* id, char const* const* labels, int count, int activeIndex, float width) {
    if (!labels || count <= 0) return -1;

    float const  scale     = uiScale();
    float const  resolvedW = (width < 0.0f) ? availContentWidth() : std::max(1.0f, width);
    float const  height    = metrics::control();
    float const  outerR    = 8.0f * scale;
    float const  inset     = std::round(2.0f * scale);
    float const  innerR    = std::max(2.0f, outerR - inset);
    ImVec2 const origin    = ImGui::GetCursorScreenPos();
    ImVec2 const maxPos    = {origin.x + resolvedW, origin.y + height};
    auto* const  dl        = ImGui::GetWindowDrawList();

    // Recessed trough.
    dl->AddRectFilled(origin, maxPos, applyStyleAlpha(kRecessedBg), outerR);
    dl->AddRect(origin, maxPos, applyStyleAlpha(theme::kBorderSubtle), outerR, 0, 1.0f);

    float const innerLeft = origin.x + inset;
    float const innerW    = std::max(1.0f, resolvedW - inset * 2.0f);
    float const innerTop  = origin.y + inset;
    float const innerH    = std::max(1.0f, height - inset * 2.0f);
    int         selected  = -1;

    ImGui::PushID((id && *id != '\0') ? id : "##segmented");
    for (int i = 0; i < count; ++i) {
        float const  segMinX = std::round(innerLeft + (innerW * static_cast<float>(i)) / static_cast<float>(count));
        float const  segMaxX = std::round(innerLeft + (innerW * static_cast<float>(i + 1)) / static_cast<float>(count));
        float const  segW    = std::max(1.0f, segMaxX - segMinX);
        ImVec2 const segMin{segMinX, innerTop};
        ImVec2 const segMax{segMinX + segW, innerTop + innerH};

        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(segMin);
        bool const clicked = ImGui::InvisibleButton("##seg", {segW, innerH});
        bool const hovered = ImGui::IsItemHovered();
        bool const active  = (i == activeIndex);
        if (clicked && !active) {
            selected = i;
        }

        if (active) {
            dl->AddRectFilled(segMin, segMax, applyStyleAlpha(kSegmentActiveBg), innerR);
            drawTopSpecularHighlight(dl, segMin, segMax, innerR, applyStyleAlpha(theme::kTopHighlight));
            dl->AddRect(segMin, segMax, applyStyleAlpha(theme::kBorder), innerR, 0, 1.0f);
        } else if (hovered) {
            dl->AddRectFilled(segMin, segMax, applyStyleAlpha(kHeaderHoverTint), innerR);
        }

        std::string_view const vis = visibleLabel(labels[i]);
        if (!vis.empty()) {
            float const   clipPad    = (segW < 92.0f * scale) ? (2.5f * scale) : (6.0f * scale);
            float const   clipL      = segMin.x + clipPad;
            float const   clipR      = std::max(clipL + 1.0f, segMax.x - clipPad);
            float const   availTextW = std::max(1.0f, clipR - clipL);
            ImFont* const font       = ImGui::GetFont();
            float const   baseSize   = ImGui::GetFontSize();
            float const   rawW = font->CalcTextSizeA(baseSize, FLT_MAX, 0.0f, vis.data(), vis.data() + vis.size()).x;
            float const   fitScale =
                (rawW > availTextW && rawW > 0.0f) ? std::clamp(availTextW / rawW, 0.80f, 1.0f) : 1.0f;
            float const       drawSize = baseSize * fitScale;
            std::string const shown    = ellipsizeToFontWidth(font, drawSize, vis, availTextW);
            ImVec2 const      textSize =
                font->CalcTextSizeA(drawSize, FLT_MAX, 0.0f, shown.data(), shown.data() + shown.size());
            float const textX   = std::max(clipL, std::round(segMin.x + (segW - textSize.x) * 0.5f));
            float const textY   = std::floor(segMin.y + (innerH - textSize.y) * 0.5f);
            ImU32 const textCol = (active || hovered) ? theme::kText : theme::kTextSecondary;
            dl->PushClipRect({clipL, segMin.y}, {clipR, segMax.y}, true);
            dl->AddText(
                font,
                drawSize,
                {textX, textY},
                applyStyleAlpha(textCol),
                shown.data(),
                shown.data() + shown.size()
            );
            dl->PopClipRect();
        }
        ImGui::PopID();
    }
    ImGui::PopID();

    ImGui::SetCursorScreenPos({origin.x, maxPos.y});
    ImGui::Dummy({resolvedW, 0.0f});
    return selected;
}

namespace {

template <int N>
bool vecNInputRow(
    char const*                      id,
    char const*                      label,
    std::array<char const*, N> const axisLabels,
    std::array<ImU32, N> const       axisColors,
    float*                           values,
    float                            speed,
    float                            minVal,
    float                            maxVal,
    char const*                      format,
    bool*                            activeEditEnded
) {
    if (activeEditEnded) *activeEditEnded = false;
    if (!values) return false;

    float const scale    = uiScale();
    bool const  isTouch  = metrics::activeUiMetrics().isTouch();
    float const availW   = availContentWidth();
    bool const  compact3 = (N == 3 && !isTouch);
    float const approx3W = (availW - std::round(4.0f * scale) * 2.0f) / 3.0f;
    float const gap      = (compact3 && approx3W < 92.0f * scale) ? std::round(3.0f * scale) : std::round(4.0f * scale);
    bool const  narrow3  = compact3 && approx3W < 96.0f * scale;
    bool const  veryNarrow3      = compact3 && approx3W < 84.0f * scale;
    float const narrow3FontScale = veryNarrow3 ? 0.78f : 0.86f;
    if (narrow3) {
        ImGui::SetWindowFontScale(narrow3FontScale);
    }
    float const            fontSize = ImGui::GetFontSize();
    float const            cellH    = isTouch
                                        ? std::max(std::round(42.0f * scale), std::round(metrics::activeUiMetrics().minHitSizePx))
                                        : metrics::control();
    float const            rounding = 6.0f * scale;
    float const            safeSpd  = (std::isfinite(speed) && speed > 0.0f) ? speed : 0.05f;
    char const* const      safeFmt  = (format && *format != '\0') ? format : "%.3f";
    bool const             bounded  = std::isfinite(minVal) && std::isfinite(maxVal) && (minVal < maxVal);
    ImGuiSliderFlags const flags    = bounded ? ImGuiSliderFlags_AlwaysClamp : ImGuiSliderFlags_None;

    ImGui::PushID((id && *id != '\0') ? id : (label && *label != '\0' ? label : "##vec_row"));

    if (label && *label != '\0') {
        if (narrow3) ImGui::SetWindowFontScale(1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kTextDim);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        ImGui::SetCursorScreenPos(
            {ImGui::GetCursorScreenPos().x, ImGui::GetItemRectMax().y + std::round(3.0f * scale)}
        );
        if (narrow3) ImGui::SetWindowFontScale(narrow3FontScale);
    }

    ImVec2 const rowOrigin = ImGui::GetCursorScreenPos();
    auto* const  dl        = ImGui::GetWindowDrawList();
    float const  usableW   = std::max(static_cast<float>(N) * 24.0f, availW - gap * static_cast<float>(N - 1));
    float const  padY      = std::max(1.0f, std::floor((cellH - fontSize) * 0.5f));
    float const  framePadX = veryNarrow3 ? (1.0f * scale) : (compact3 ? (1.5f * scale) : (4.0f * scale));
    float const  barW      = compact3 ? std::round(2.0f * scale) : std::max(2.0f, 2.5f * scale);
    float const  barInsetX =
        veryNarrow3 ? std::round(2.0f * scale) : (compact3 ? std::round(2.5f * scale) : (3.5f * scale));
    float const barInsetY = isTouch ? (7.0f * scale) : (5.0f * scale);
    float const tagGap    = veryNarrow3 ? (1.5f * scale) : (compact3 ? (2.0f * scale) : (4.0f * scale));

    bool changed = false;
    bool ended   = false;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {framePadX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);

    dl->ChannelsSplit(2);
    float cellX = rowOrigin.x;
    for (int i = 0; i < N; ++i) {
        float const  remainingW = std::max(1.0f, (rowOrigin.x + availW) - cellX);
        float const  cellW      = (i == N - 1) ? remainingW : std::floor(usableW / static_cast<float>(N));
        ImVec2 const cellMin{cellX, rowOrigin.y};
        ImVec2 const cellMax{cellX + cellW, rowOrigin.y + cellH};

        char const* const tag     = (axisLabels[i] && *axisLabels[i] != '\0') ? axisLabels[i] : "";
        float const       tagX    = cellMin.x + barInsetX + barW + tagGap;
        float const       rawTagW = (*tag != '\0') ? ImGui::CalcTextSize(tag).x : 0.0f;
        float const       maxTagW = std::max(6.0f * scale, cellW * 0.36f);
        float const       tagW    = std::min(rawTagW, maxTagW);
        float const       tagEndX = std::min(cellMax.x - 16.0f * scale, tagX + tagW + tagGap);
        float const       dragW   = std::max(16.0f * scale, cellMax.x - tagEndX);

        ImGui::PushID(i);
        dl->ChannelsSetCurrent(1);
        ImGui::SetCursorScreenPos({tagEndX, cellMin.y});
        ImGui::SetNextItemWidth(dragW);
        if (ImGui::DragFloat(
                "##val",
                &values[i],
                safeSpd,
                bounded ? minVal : 0.0f,
                bounded ? maxVal : 0.0f,
                safeFmt,
                flags
            )) {
            if (std::isfinite(values[i])) {
                if (bounded) values[i] = std::clamp(values[i], minVal, maxVal);
                changed = true;
            }
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            ended = true;
        }
        bool const itemActive = ImGui::IsItemActive();
        bool const itemHovered =
            ImGui::IsItemHovered() || (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(cellMin, cellMax));

        dl->ChannelsSetCurrent(0);
        ImU32 const cellBg = itemHovered && !itemActive ? theme::kInputBgHover : theme::kInputBg;
        ImU32 const cellBorder =
            itemActive ? theme::kAccent : (itemHovered ? theme::kBorderStrong : theme::kBorderSubtle);
        dl->AddRectFilled(cellMin, cellMax, applyStyleAlpha(cellBg), rounding);
        dl->AddRect(cellMin, cellMax, applyStyleAlpha(cellBorder), rounding, 0, 1.0f);

        // Left semantic axis bar and muted axis tag.
        ImU32 const axisCol = axisColors[i];
        dl->AddRectFilled(
            {cellMin.x + barInsetX, cellMin.y + barInsetY},
            {cellMin.x + barInsetX + barW, cellMax.y - barInsetY},
            applyStyleAlpha(axisCol),
            barW * 0.5f
        );
        if (*tag != '\0') {
            ImU32 const tagCol = applyStyleAlpha(theme::withAlpha(axisCol, (itemHovered || itemActive) ? 0xe6 : 0xbf));
            float const tagY   = widgets::textYForCentre(cellMin.y + cellH * 0.5f, tag);
            dl->PushClipRect({tagX, cellMin.y}, {tagEndX - 1.0f, cellMax.y}, true);
            dl->AddText({tagX, tagY}, tagCol, tag);
            dl->PopClipRect();
        }
        ImGui::PopID();

        cellX += cellW + gap;
    }
    dl->ChannelsMerge();
    if (narrow3) {
        ImGui::SetWindowFontScale(1.0f);
    }

    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);

    ImGui::SetCursorScreenPos({rowOrigin.x, rowOrigin.y + cellH});
    ImGui::Dummy({availW, 0.0f});
    ImGui::PopID();

    if (activeEditEnded) *activeEditEnded = ended;
    return changed;
}

} // namespace

bool vec3InputRow(
    char const* id,
    char const* label,
    float       values[3],
    float       speed,
    float       minVal,
    float       maxVal,
    char const* format,
    bool*       activeEditEnded
) {
    return vecNInputRow<3>(
        id,
        label,
        {"X", "Y", "Z"},
        {theme::kAxisX, theme::kAxisY, theme::kAxisZ},
        values,
        speed,
        minVal,
        maxVal,
        format,
        activeEditEnded
    );
}

bool vec2InputRow(
    char const* id,
    char const* label,
    char const* axis0Label,
    char const* axis1Label,
    float       values[2],
    float       speed,
    float       minVal,
    float       maxVal,
    char const* format,
    bool*       activeEditEnded
) {
    return vecNInputRow<2>(
        id,
        label,
        {axis0Label ? axis0Label : "X", axis1Label ? axis1Label : "Y"},
        {theme::kAxisX, theme::kAxisY},
        values,
        speed,
        minVal,
        maxVal,
        format,
        activeEditEnded
    );
}

namespace {

ImGuiID sPointerDragId{0};
float   sPointerDragStart{0.0f};
bool    sPointerDragMoved{false};

ImGuiID sTouchDragId{0};
float   sTouchDragStart{0.0f};
float   sTouchDragValue{0.0f};
bool    sTouchDragMoved{false};

float sNumEditBuffer{0.0f};
bool  sNumEditFocus{false};

std::string formatSliderValue(float val, char const* fmt) {
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), fmt, static_cast<double>(val));
    return std::string(buf);
}

void drawModernSliderTrack(
    ImDrawList* dl,
    ImVec2      trackMin,
    ImVec2      trackMax,
    float       railLeft,
    float       railRight,
    float       norm,
    bool        hovered,
    bool        active,
    bool        isTouch,
    float       scale
) {
    float const clampedNorm = std::clamp(norm, 0.0f, 1.0f);
    float const railH   = isTouch ? std::max(5.0f, std::round(6.0f * scale)) : std::max(3.0f, std::round(4.0f * scale));
    float const centerY = std::round((trackMin.y + trackMax.y) * 0.5f);
    float const railTop = std::round(centerY - railH * 0.5f);
    float const railBot = railTop + railH;
    float const railR   = railH * 0.5f;
    float const thumbX  = std::round(railLeft + clampedNorm * std::max(1.0f, railRight - railLeft));

    // Recessed rounded track with subtle hairline border.
    dl->AddRectFilled({railLeft, railTop}, {railRight, railBot}, applyStyleAlpha(kRecessedBg), railR);
    dl->AddRect({railLeft, railTop}, {railRight, railBot}, applyStyleAlpha(theme::kBorderSubtle), railR, 0, 1.0f);

    // Luminous accent active fill bar.
    if (thumbX > railLeft + 0.5f) {
        ImU32 const fillCol = active ? theme::kAccentHover : theme::kAccent;
        dl->AddRectFilled({railLeft, railTop}, {thumbX, railBot}, applyStyleAlpha(fillCol), railR);
    }

    // Crisp circular white thumb growing +1.5px diameter on hover/active with dark shadow ring and drag halo.
    float const baseR  = isTouch ? (9.0f * scale) : (6.0f * scale);
    float const thumbR = baseR + ((hovered || active) ? (0.75f * scale) : 0.0f);
    if (active) {
        dl->AddCircleFilled(
            {thumbX, centerY},
            thumbR + 4.0f * scale,
            applyStyleAlpha(theme::withAlpha(theme::kAccent, 0x38)),
            24
        );
    }
    dl->AddCircleFilled({thumbX, centerY + 0.5f * scale}, thumbR + 1.25f * scale, applyStyleAlpha(kThumbShadow), 24);
    dl->AddCircleFilled({thumbX, centerY}, thumbR, applyStyleAlpha(kWhite), 24);
}

bool drawStepperGlyphButton(char const* id, ImVec2 pos, float size, bool isPlus, bool enabled, float scale) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = theme::kSurfaceInteractive;
    ImU32 border = theme::kBorder;
    ImU32 glyph  = theme::kText;
    if (!enabled) {
        fill   = scaleAlpha(theme::kSurfaceRaised, 0.55f);
        border = theme::kBorderSubtle;
        glyph  = scaleAlpha(theme::kTextDim, 0.50f);
    } else if (held) {
        fill   = theme::kSurfaceActive;
        border = theme::kAccent;
        glyph  = kWhite;
    } else if (hovered) {
        fill   = theme::kSurfaceHover;
        border = theme::kBorderStrong;
        glyph  = kWhite;
    }

    auto*        dl       = ImGui::GetWindowDrawList();
    ImVec2 const maxPos   = {pos.x + size, pos.y + size};
    float const  rounding = size * 0.5f;
    dl->AddRectFilled(pos, maxPos, applyStyleAlpha(fill), rounding);
    if (enabled && !held) {
        drawTopSpecularHighlight(dl, pos, maxPos, rounding, applyStyleAlpha(theme::kTopHighlight));
    }
    dl->AddRect(pos, maxPos, applyStyleAlpha(border), rounding, 0, 1.0f);

    ImVec2 const center = {std::round(pos.x + size * 0.5f), std::round(pos.y + size * 0.5f)};
    float const  arm    = std::round(std::min(size * 0.20f, 6.5f * scale));
    float const  thick  = std::max(1.5f, 1.8f * scale);
    ImU32 const  gCol   = applyStyleAlpha(glyph);
    dl->AddLine({center.x - arm, center.y}, {center.x + arm, center.y}, gCol, thick);
    if (isPlus) {
        dl->AddLine({center.x, center.y - arm}, {center.x, center.y + arm}, gCol, thick);
    }
    return enabled && clicked;
}

bool drawSubtleResetIcon(char const* id, ImVec2 pos, float size, bool enabled, char const* tooltip, float scale) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();
    if (enabled && tooltip && *tooltip != '\0') widgets::itemTooltip(tooltip);

    auto*        dl       = ImGui::GetWindowDrawList();
    ImVec2 const maxPos   = {pos.x + size, pos.y + size};
    float const  rounding = 6.0f * scale;
    if (enabled && (hovered || held)) {
        dl->AddRectFilled(pos, maxPos, applyStyleAlpha(held ? kSubtleActiveFill : kSubtleHoverFill), rounding);
    }
    ImU32 const iconCol =
        !enabled ? scaleAlpha(theme::kTextDim, 0.35f) : ((hovered || held) ? theme::kText : theme::kTextDim);
    widgets::drawIconAtCentre(dl, ICON_RESET, {pos.x + size * 0.5f, pos.y + size * 0.5f}, applyStyleAlpha(iconCol));
    return enabled && clicked;
}

float clampSliderValue(float val, float minVal, float maxVal, bool allowExceedMax) {
    return allowExceedMax ? std::max(val, minVal) : std::clamp(val, minVal, maxVal);
}

bool drawDirectNumericEditPopup(
    float*      value,
    float       minVal,
    float       maxVal,
    float       clampedDefault,
    char const* fmt,
    bool        antiDriftTouch,
    bool        allowExceedMax,
    float       scale,
    bool&       ended
) {
    float const popupMinW = antiDriftTouch ? std::max(196.0f * scale, 180.0f) : 164.0f * scale;
    if (!widgets::beginAnchoredPopup("##num-edit", popupMinW)) return false;

    bool        changed = false;
    float const btnH    = antiDriftTouch
                            ? std::max(std::round(44.0f * scale), std::round(metrics::activeUiMetrics().minHitSizePx))
                            : metrics::control();
    float const padY    = std::max(3.0f * scale, std::floor((btnH - ImGui::GetFontSize()) * 0.5f));
    float const gap     = 6.0f * scale;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.0f * scale, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::SetNextItemWidth(std::max(120.0f * scale, popupMinW - 12.0f * scale));
    if (sNumEditFocus) {
        ImGui::SetKeyboardFocusHere();
        sNumEditFocus = false;
    }
    bool const enterPressed = ImGui::InputFloat(
        "##direct-val",
        &sNumEditBuffer,
        0.0f,
        0.0f,
        fmt,
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
    );
    ImGui::PopStyleVar(2);

    ImGui::Dummy({0.0f, 4.0f * scale});
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const halfW  = std::floor((availW - gap) * 0.5f);

    bool const resetClicked =
        drawStyledButton("##num-reset", ICON_RESET, halfW, true, ButtonVariant::Secondary, nullptr);
    ImGui::SameLine(0.0f, gap);
    bool const confirmClicked = drawStyledButton(
        "##num-ok",
        ICON_CHECK,
        std::max(1.0f, availW - halfW - gap),
        true,
        ButtonVariant::Primary,
        nullptr
    );

    if (resetClicked) {
        if (std::abs(clampedDefault - *value) > 1e-6f) {
            *value  = clampedDefault;
            changed = true;
            ended   = true;
        }
        ImGui::CloseCurrentPopup();
    } else if (enterPressed || confirmClicked) {
        if (std::isfinite(sNumEditBuffer)) {
            float const clamped = clampSliderValue(sNumEditBuffer, minVal, maxVal, allowExceedMax);
            if (std::abs(clamped - *value) > 1e-6f) {
                *value  = clamped;
                changed = true;
                ended   = true;
            }
        }
        ImGui::CloseCurrentPopup();
    }

    widgets::endAnchoredPopup();
    return changed;
}

} // namespace

bool numericSliderRow(
    char const* id,
    char const* label,
    float*      value,
    float       minVal,
    float       maxVal,
    float       step,
    char const* format,
    float       defaultValue,
    bool        antiDriftTouch,
    bool*       activeEditEnded,
    bool        allowExceedMax
) {
    if (activeEditEnded) *activeEditEnded = false;
    if (!value || !std::isfinite(minVal) || !std::isfinite(maxVal) || minVal > maxVal) return false;

    float const scale          = uiScale();
    float const clampedDefault = std::clamp(defaultValue, minVal, maxVal);
    float const safeStep  = (std::isfinite(step) && step > 0.0f) ? step : std::max(0.01f, (maxVal - minVal) * 0.01f);
    char const* const fmt = (format && *format != '\0') ? format : "%.2f";
    float const       currentVal =
        std::isfinite(*value) ? clampSliderValue(*value, minVal, maxVal, allowExceedMax) : clampedDefault;
    float const       resetEps     = std::max(1e-4f, safeStep * 0.05f);
    bool const        isModified   = std::abs(currentVal - clampedDefault) > resetEps;
    std::string const resetTooltip = formatSliderValue(clampedDefault, fmt);
    char const* const safeLabel    = label ? label : "";
    float const       valueSpan    = std::max(1e-6f, maxVal - minVal);

    bool changed = false;
    bool ended   = false;

    ImGui::PushID(id && *id != '\0' ? id : safeLabel);

    if (!antiDriftTouch) {
        // Pointer mode: 1-line layout with muted label, custom slider track, tabular numeric pill, and subtle reset.
        float const       availW    = availContentWidth();
        float const       rowH      = metrics::control();
        float const       gap       = 6.0f * scale;
        float const       resetW    = isModified ? rowH : 0.0f;
        float const       resetGap  = isModified ? (4.0f * scale) : 0.0f;
        std::string const valueText = formatSliderValue(currentVal, fmt);
        std::string const minText   = formatSliderValue(minVal, fmt);
        std::string const maxText   = formatSliderValue(maxVal, fmt);
        float const       pillPadX  = 6.0f * scale;
        float const       maxValW   = std::max({
            ImGui::CalcTextSize(valueText.c_str()).x,
            ImGui::CalcTextSize(minText.c_str()).x,
            ImGui::CalcTextSize(maxText.c_str()).x,
        });
        float const       pillW =
            std::clamp(std::ceil(maxValW + pillPadX * 2.0f), 46.0f * scale, std::max(46.0f * scale, availW * 0.28f));
        bool const  hasLabel = (*safeLabel != '\0');
        float const labelGap = hasLabel ? gap : 0.0f;
        float labelW = hasLabel ? std::min(std::max(metrics::labelColumn(), availW * 0.28f), availW * 0.38f) : 0.0f;
        float const minTrackW = 44.0f * scale;
        float const nonLabelW = labelGap + minTrackW + gap + pillW + resetGap + resetW;
        if (hasLabel && labelW + nonLabelW > availW) {
            labelW = std::max(24.0f * scale, availW - nonLabelW);
        }
        float const  sliderW  = std::max(minTrackW, availW - labelW - labelGap - gap - pillW - resetGap - resetW);
        ImVec2 const rowStart = ImGui::GetCursorScreenPos();
        auto*        dl       = ImGui::GetWindowDrawList();

        if (hasLabel) {
            std::string const clipped = ellipsizeToWidth(safeLabel, std::max(1.0f, labelW - 2.0f * scale));
            float const       textY   = widgets::textYForCentre(rowStart.y + rowH * 0.5f, clipped.c_str());
            dl->AddText({rowStart.x, textY}, applyStyleAlpha(theme::kTextDim), clipped.c_str());
        }

        // Custom-drawn modern slider track.
        float const   trackX = rowStart.x + labelW + labelGap;
        ImVec2 const  trackMin{trackX, rowStart.y};
        ImVec2 const  trackMax{trackX + sliderW, rowStart.y + rowH};
        ImGuiID const trackId = ImGui::GetID("##ptr-track");

        ImGui::SetCursorScreenPos(trackMin);
        ImGui::InvisibleButton("##ptr-track", {sliderW, rowH});
        bool const trackHovered     = ImGui::IsItemHovered();
        bool const trackActivated   = ImGui::IsItemActivated();
        bool const trackActive      = ImGui::IsItemActive();
        bool const trackDeactivated = ImGui::IsItemDeactivated();

        float const baseThumbR = 6.0f * scale;
        float const railLeft   = trackMin.x + baseThumbR + 2.0f * scale;
        float const railRight  = std::max(railLeft + 1.0f, trackMax.x - baseThumbR - 2.0f * scale);
        float const railSpan   = std::max(1.0f, railRight - railLeft);

        auto const sampleFromMouse = [&]() -> float {
            float const t = std::clamp((ImGui::GetIO().MousePos.x - railLeft) / railSpan, 0.0f, 1.0f);
            return std::clamp(minVal + t * valueSpan, minVal, maxVal);
        };

        bool openDirectEdit = false;
        if (trackHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            openDirectEdit = true;
            if (sPointerDragId == trackId) {
                sPointerDragId    = 0;
                sPointerDragMoved = false;
            }
        } else if (trackActivated && ImGui::GetIO().KeyCtrl) {
            openDirectEdit = true;
        } else if (trackActivated) {
            float const nextVal = sampleFromMouse();
            sPointerDragId      = trackId;
            sPointerDragStart   = currentVal;
            sPointerDragMoved   = std::abs(nextVal - currentVal) > 1e-6f;
            if (sPointerDragMoved) {
                *value  = nextVal;
                changed = true;
            }
        } else if (trackActive && sPointerDragId == trackId && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            float const nextVal = sampleFromMouse();
            if (std::abs(nextVal - *value) > 1e-6f) {
                *value            = nextVal;
                sPointerDragMoved = true;
                changed           = true;
            }
        } else if (trackDeactivated && sPointerDragId == trackId) {
            if (sPointerDragMoved && std::abs(*value - sPointerDragStart) > 1e-6f) {
                ended = true;
            }
            sPointerDragId    = 0;
            sPointerDragMoved = false;
        }

        float const liveVal =
            std::isfinite(*value) ? clampSliderValue(*value, minVal, maxVal, allowExceedMax) : currentVal;
        float const norm    = std::clamp((liveVal - minVal) / valueSpan, 0.0f, 1.0f);
        drawModernSliderTrack(
            dl,
            trackMin,
            trackMax,
            railLeft,
            railRight,
            norm,
            trackHovered,
            trackActive,
            false,
            scale
        );

        // Right-aligned tabular numeric pill; clicking opens direct InputFloat edit.
        float const  pillX = trackMax.x + gap;
        ImVec2 const pillMin{pillX, rowStart.y};
        ImVec2 const pillMax{pillX + pillW, rowStart.y + rowH};
        ImGui::SetCursorScreenPos(pillMin);
        if (ImGui::InvisibleButton("##value-pill", {pillW, rowH}) || openDirectEdit) {
            sNumEditBuffer = liveVal;
            sNumEditFocus  = true;
            widgets::openAnchoredPopup("##num-edit");
        }
        bool const  pillHovered = ImGui::IsItemHovered();
        bool const  pillActive  = ImGui::IsItemActive();
        float const pillRound   = 6.0f * scale;
        ImU32 const pillFill = pillActive ? theme::kSurfaceActive : (pillHovered ? theme::kSurfaceHover : kRecessedBg);
        ImU32 const pillBorder =
            pillActive ? theme::kAccent : (pillHovered ? theme::kBorderStrong : theme::kBorderSubtle);
        dl->AddRectFilled(pillMin, pillMax, applyStyleAlpha(pillFill), pillRound);
        dl->AddRect(pillMin, pillMax, applyStyleAlpha(pillBorder), pillRound, 0, 1.0f);

        std::string const liveText  = formatSliderValue(liveVal, fmt);
        float const       liveTextW = ImGui::CalcTextSize(liveText.c_str()).x;
        float const       clipL     = pillMin.x + pillPadX;
        float const       clipR     = std::max(clipL + 1.0f, pillMax.x - pillPadX);
        float const       pillTextX = std::max(clipL, std::round(clipR - liveTextW));
        float const       pillTextY = widgets::textYForCentre(pillMin.y + rowH * 0.5f, liveText.c_str());
        dl->PushClipRect({clipL, pillMin.y}, {clipR, pillMax.y}, true);
        dl->AddText({pillTextX, pillTextY}, applyStyleAlpha(theme::kText), liveText.c_str());
        dl->PopClipRect();

        if (drawDirectNumericEditPopup(
                value,
                minVal,
                maxVal,
                clampedDefault,
                fmt,
                false,
                allowExceedMax,
                scale,
                ended
            )) {
            changed = true;
        }

        if (isModified) {
            ImVec2 const resetPos{pillMax.x + resetGap, rowStart.y};
            if (drawSubtleResetIcon("##reset", resetPos, rowH, true, resetTooltip.c_str(), scale)) {
                *value  = clampedDefault;
                changed = true;
                ended   = true;
            }
        }

        ImGui::SetCursorScreenPos({rowStart.x, rowStart.y + rowH});
        ImGui::Dummy({availW, 0.0f});
    } else {
        // Touch anti-drift mode: top label + recessed tappable numeric pill + reset; bottom >=44dp [-] slider [+].
        float const availW = availContentWidth();
        float const gap    = 6.0f * scale;
        float const touchH = std::max(std::round(44.0f * scale), std::round(metrics::activeUiMetrics().minHitSizePx));
        float const topH   = std::max(std::round(30.0f * scale), std::round(touchH * 0.76f));
        float const rowGap = 3.0f * scale;

        ImGuiID const trackId   = ImGui::GetID("##touch-track");
        float const   shownVal  = (sTouchDragId == trackId) ? sTouchDragValue : currentVal;
        std::string   valueText = formatSliderValue(shownVal, fmt);

        ImVec2 const topOrigin = ImGui::GetCursorScreenPos();
        auto*        dl        = ImGui::GetWindowDrawList();

        float const resetSize  = topH;
        float const pillPadX   = 10.0f * scale;
        float const valueTextW = ImGui::CalcTextSize(valueText.c_str()).x;
        float const pillW      = std::min(availW * 0.48f, std::max(64.0f * scale, valueTextW + pillPadX * 2.0f));
        float const resetX     = topOrigin.x + availW - resetSize;
        float const pillX      = resetX - gap - pillW;
        float const maxLabelW  = std::max(1.0f, pillX - topOrigin.x - gap);

        if (*safeLabel != '\0') {
            std::string const clipped = ellipsizeToWidth(safeLabel, maxLabelW);
            float const       textY   = widgets::textYForCentre(topOrigin.y + topH * 0.5f, clipped.c_str());
            dl->AddText({topOrigin.x, textY}, applyStyleAlpha(theme::kTextSecondary), clipped.c_str());
        }

        ImVec2 const pillMin{pillX, topOrigin.y};
        ImVec2 const pillMax{pillX + pillW, topOrigin.y + topH};
        ImGui::SetCursorScreenPos(pillMin);
        if (ImGui::InvisibleButton("##value-pill", {pillW, topH})) {
            sNumEditBuffer = clampSliderValue(shownVal, minVal, maxVal, allowExceedMax);
            sNumEditFocus  = true;
            widgets::openAnchoredPopup("##num-edit");
        }
        bool const  pillHovered = ImGui::IsItemHovered();
        bool const  pillActive  = ImGui::IsItemActive();
        float const pillRound   = topH * 0.5f;
        dl->AddRectFilled(
            pillMin,
            pillMax,
            applyStyleAlpha(pillActive ? theme::kSurfaceActive : (pillHovered ? theme::kSurfaceHover : kRecessedBg)),
            pillRound
        );
        dl->AddRect(
            pillMin,
            pillMax,
            applyStyleAlpha((pillHovered || pillActive) ? theme::kAccent : theme::kBorder),
            pillRound,
            0,
            1.0f
        );
        float const pillTextX = std::round(pillMin.x + (pillW - valueTextW) * 0.5f);
        float const pillTextY = widgets::textYForCentre(pillMin.y + topH * 0.5f, valueText.c_str());
        dl->PushClipRect({pillMin.x + 4.0f * scale, pillMin.y}, {pillMax.x - 4.0f * scale, pillMax.y}, true);
        dl->AddText({pillTextX, pillTextY}, applyStyleAlpha(theme::kText), valueText.c_str());
        dl->PopClipRect();

        if (drawDirectNumericEditPopup(
                value,
                minVal,
                maxVal,
                clampedDefault,
                fmt,
                true,
                allowExceedMax,
                scale,
                ended
            )) {
            changed = true;
        }

        if (drawSubtleResetIcon("##reset", {resetX, topOrigin.y}, resetSize, isModified, resetTooltip.c_str(), scale)) {
            *value       = clampedDefault;
            changed      = true;
            ended        = true;
            sTouchDragId = (sTouchDragId == trackId) ? 0 : sTouchDragId;
        }

        ImVec2 const bottomOrigin{topOrigin.x, topOrigin.y + topH + rowGap};
        float const  stepW  = touchH;
        float const  trackX = bottomOrigin.x + stepW + gap;
        float const  trackW = std::max(48.0f * scale, availW - stepW * 2.0f - gap * 2.0f);
        float const  incX   = trackX + trackW + gap;

        bool const canDec = currentVal > minVal + 1e-6f;
        if (drawStepperGlyphButton("##dec", bottomOrigin, stepW, false, canDec, scale)) {
            float const nextVal = clampSliderValue(currentVal - safeStep, minVal, maxVal, allowExceedMax);
            if (std::abs(nextVal - *value) > 1e-6f) {
                *value  = nextVal;
                changed = true;
                ended   = true;
            }
        }

        // Anti-drift slider track: updates only while pressed; commits cached value on lift-off without release jitter.
        ImVec2 const trackMin{trackX, bottomOrigin.y};
        ImVec2 const trackMax{trackX + trackW, bottomOrigin.y + touchH};
        ImGui::SetCursorScreenPos(trackMin);
        ImGui::InvisibleButton("##touch-track", {trackW, touchH});
        bool const trackHovered     = ImGui::IsItemHovered();
        bool const trackActivated   = ImGui::IsItemActivated();
        bool const trackActive      = ImGui::IsItemActive();
        bool const trackDeactivated = ImGui::IsItemDeactivated();

        float const baseThumbR = 9.0f * scale;
        float const railLeft   = trackMin.x + baseThumbR + 2.0f * scale;
        float const railRight  = std::max(railLeft + 1.0f, trackMax.x - baseThumbR - 2.0f * scale);
        float const railSpan   = std::max(1.0f, railRight - railLeft);

        auto const sampleFromMouse = [&]() -> float {
            float const t = std::clamp((ImGui::GetIO().MousePos.x - railLeft) / railSpan, 0.0f, 1.0f);
            return std::clamp(minVal + t * valueSpan, minVal, maxVal);
        };

        if (trackActivated) {
            float const nextVal = sampleFromMouse();
            sTouchDragId        = trackId;
            sTouchDragStart     = currentVal;
            sTouchDragValue     = nextVal;
            sTouchDragMoved     = std::abs(nextVal - currentVal) > 1e-6f;
            if (sTouchDragMoved) {
                *value  = nextVal;
                changed = true;
            }
        } else if (trackActive && sTouchDragId == trackId && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            float const nextVal = sampleFromMouse();
            if (std::abs(nextVal - sTouchDragValue) > 1e-6f) {
                sTouchDragValue = nextVal;
                sTouchDragMoved = true;
            }
            *value = sTouchDragValue;
            if (sTouchDragMoved) changed = true;
        } else if (trackDeactivated && sTouchDragId == trackId) {
            if (sTouchDragMoved && std::abs(sTouchDragValue - sTouchDragStart) > 1e-6f) {
                *value  = sTouchDragValue;
                changed = true;
                ended   = true;
            }
            sTouchDragId    = 0;
            sTouchDragMoved = false;
        }

        float const displayVal =
            (trackActive && sTouchDragId == trackId)
                ? sTouchDragValue
                : (std::isfinite(*value) ? clampSliderValue(*value, minVal, maxVal, allowExceedMax) : currentVal);
        float const norm = std::clamp((displayVal - minVal) / valueSpan, 0.0f, 1.0f);
        drawModernSliderTrack(
            dl,
            trackMin,
            trackMax,
            railLeft,
            railRight,
            norm,
            trackHovered,
            trackActive,
            true,
            scale
        );

        bool const canInc = allowExceedMax || (currentVal < maxVal - 1e-6f);
        if (drawStepperGlyphButton("##inc", {incX, bottomOrigin.y}, stepW, true, canInc, scale)) {
            float const nextVal = clampSliderValue(currentVal + safeStep, minVal, maxVal, allowExceedMax);
            if (std::abs(nextVal - *value) > 1e-6f) {
                *value  = nextVal;
                changed = true;
                ended   = true;
            }
        }

        ImGui::SetCursorScreenPos({topOrigin.x, bottomOrigin.y + touchH});
        ImGui::Dummy({availW, 0.0f});
    }

    ImGui::PopID();

    if (activeEditEnded) *activeEditEnded = ended;
    return changed;
}

} // namespace playback::editor::ui::property
