#include "PropertyControls.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace playback::editor::ui::property {

namespace {

constexpr ImU32 kSectionColor         = theme::kSection;
constexpr ImU32 kSectionHoverColor    = theme::kSectionHover;
constexpr ImU32 kSectionAccentColor   = theme::kAccent;
constexpr ImU32 kFineDividerColor     = theme::kFineDivider;

// Padding follows the font, so the inspector keeps its proportions at every UI scale.
float uiScale() { return metrics::scale(); }

float availContentWidth() { return std::max(1.0f, ImGui::GetContentRegionAvail().x); }

ImU32 brightenAccent(ImU32 color) {
    auto const mix = [](uint32_t channel) { return static_cast<int>(channel + ((255u - channel) * 35u) / 100u); };
    return IM_COL32(
        mix((color >> IM_COL32_R_SHIFT) & 0xffu),
        mix((color >> IM_COL32_G_SHIFT) & 0xffu),
        mix((color >> IM_COL32_B_SHIFT) & 0xffu),
        0xff
    );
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
    float const   padX     = 6.0f * scale;
    float const   padY     = 2.0f * scale;
    ImVec2 const  textSize = text.empty()
                               ? ImVec2{0.0f, fontSize}
                               : font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
    ImVec2 const  size{std::ceil(textSize.x + padX * 2.0f), std::ceil(fontSize + padY * 2.0f)};
    return {font, fontSize, padX, padY, textSize, size};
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

    drawList->AddRectFilled(minPos, maxPos, theme::withAlpha(accentColor, 0x2a), rounding);
    drawList->AddRect(minPos, maxPos, theme::withAlpha(accentColor, 0x78), rounding, 0, 1.0f);

    float const textLeft  = minPos.x + layout.padX;
    float const textRight = std::max(textLeft + 1.0f, maxPos.x - layout.padX);
    float const textY     = minPos.y + std::floor((height - layout.textSize.y) * 0.5f);
    drawList->PushClipRect({textLeft, minPos.y}, {textRight, maxPos.y}, true);
    drawList->AddText(
        layout.font,
        layout.fontSize,
        {textLeft, textY},
        brightenAccent(accentColor),
        text.data(),
        text.data() + text.size()
    );
    drawList->PopClipRect();
}

void drawSwitchControl(ImDrawList* drawList, ImVec2 minPos, ImVec2 size, bool value, bool hovered, bool disabled) {
    float const  scale    = uiScale();
    float const  rounding = size.y * 0.5f;
    ImVec2 const maxPos   = {minPos.x + size.x, minPos.y + size.y};

    ImU32 trackFill   = value ? (hovered && !disabled ? theme::kButtonPrimaryHover : theme::kAccent)
                              : (hovered && !disabled ? theme::kButtonHover : theme::kInputBgActive);
    ImU32 trackBorder = value ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    ImU32 knobColor   = value ? theme::kIconHighlight : theme::kTextDim;
    if (disabled) {
        trackFill   = theme::withAlpha(trackFill, 0x60);
        trackBorder = theme::withAlpha(trackBorder, 0x60);
        knobColor   = theme::withAlpha(knobColor, 0x70);
    }

    drawList->AddRectFilled(minPos, maxPos, trackFill, rounding);
    drawList->AddRect(minPos, maxPos, trackBorder, rounding, 0, 1.0f);

    float const pad   = 2.0f * scale;
    float const knobR = std::max(2.0f, (size.y - pad * 2.0f) * 0.5f);
    float const knobX = value ? (maxPos.x - pad - knobR) : (minPos.x + pad + knobR);
    float const knobY = minPos.y + size.y * 0.5f;
    drawList->AddCircleFilled({knobX, knobY}, knobR, knobColor);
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

struct ButtonPalette {
    ImU32 fill;
    ImU32 hover;
    ImU32 active;
    ImU32 border;
    ImU32 text;
};

ButtonPalette paletteFor(ButtonVariant variant) {
    switch (variant) {
    case ButtonVariant::Primary:
        return {
            theme::kButtonPrimary,
            theme::kButtonPrimaryHover,
            theme::kButtonPrimaryActive,
            theme::kButtonPrimaryBorder,
            theme::kIconHighlight,
        };
    case ButtonVariant::Warning:
        return {
            theme::kButtonWarning,
            theme::kButtonWarningHover,
            theme::kButtonWarningActive,
            theme::kButtonWarningBorder,
            theme::kButtonWarningText,
        };
    case ButtonVariant::Danger:
        return {
            theme::kButtonDanger,
            theme::kButtonDangerHover,
            theme::kButtonDangerActive,
            theme::kButtonDangerBorder,
            theme::kButtonDangerText,
        };
    case ButtonVariant::Subtle:
        return {
            theme::kButtonSubtle,
            theme::kButtonSubtleHover,
            theme::kButtonSubtleActive,
            theme::kButtonSubtleBorder,
            theme::kText,
        };
    case ButtonVariant::Secondary:
    default:
        return {
            theme::kButton,
            theme::kButtonHover,
            theme::kButtonActive,
            theme::kButtonBorder,
            theme::kIconActive,
        };
    }
}

std::string buildButtonLabel(char const* label, char const* icon) {
    if (!icon || *icon == '\0') return label ? std::string(label) : std::string{};
    return std::string(icon) + "  " + (label ? label : "");
}

bool drawStyledButton(
    std::string const& fullLabel,
    float              width,
    bool               enabled,
    ButtonVariant      variant,
    char const*        tooltip
) {
    float const   scale         = uiScale();
    float const   height        = std::round(ImGui::GetFontSize() + 11.0f * scale);
    float const   resolvedWidth = (width < 0.0f) ? availContentWidth() : width;
    ButtonPalette palette       = paletteFor(variant);

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {10.0f * scale, 4.0f * scale});
    ImGui::PushStyleColor(ImGuiCol_Button, palette.fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.active);
    ImGui::PushStyleColor(ImGuiCol_Border, palette.border);
    ImGui::PushStyleColor(ImGuiCol_Text, palette.text);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::Button(fullLabel.c_str(), {resolvedWidth, height});
    ImGui::EndDisabled();
    if (tooltip && *tooltip != '\0') widgets::itemTooltip(tooltip);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);
    return clicked;
}

// Cuts text to whole UTF-8 characters that fit maxWidth together with a trailing "…".
std::string ellipsizeToWidth(std::string_view text, float maxWidth) {
    auto const width = [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; };
    if (width(text) <= maxWidth) return std::string(text);
    constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
    std::size_t                end       = text.size();
    while (end > 0) {
        do {
            --end;
        } while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80);
        std::string out(text.substr(0, end));
        while (!out.empty() && out.back() == ' ') out.pop_back();
        out += kEllipsis;
        if (width(out) <= maxWidth) return out;
    }
    return std::string(kEllipsis);
}

} // namespace

void beginInspector(std::string_view title, std::string_view objectName) {
    beginInspector(title, objectName, InspectorHeaderOptions{});
}

void beginInspector(std::string_view title, std::string_view subtitle, InspectorHeaderOptions const& options) {
    float const  scale    = uiScale();
    float const  fontSize = ImGui::GetFontSize();
    float const  padY     = 7.0f * scale;
    float const  minSlotH = options.renderRightSlot ? (metrics::iconButton() + 8.0f * scale) : 0.0f;
    float const  height   = std::max(std::round(fontSize + padY * 2.0f), std::round(minSlotH));
    float const  width    = availContentWidth();
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    ImVec2 const maximum  = {origin.x + width, origin.y + height};
    auto*        drawList = ImGui::GetWindowDrawList();

    ImGui::Dummy({width, height});

    // One unframed line: bold title, then the badge and the dim subtitle.
    float const textX     = origin.x + 2.0f * scale;
    float       textRight = std::max(textX + 1.0f, maximum.x);

    if (options.renderRightSlot) {
        float const reservedW = options.rightSlotWidth > 0.0f ? options.rightSlotWidth : metrics::iconButton();
        float const slotX     = std::max(textX + 24.0f * scale, maximum.x - reservedW);
        float const slotY     = origin.y + std::floor((height - metrics::iconButton()) * 0.5f);
        ImGui::SetCursorScreenPos({slotX, slotY});
        ImGui::PushID("##InspectorHeaderRight");
        ImGui::BeginGroup();
        options.renderRightSlot();
        ImGui::Dummy({0.0f, 0.0f});
        ImGui::EndGroup();
        ImGui::PopID();
        textRight = std::max(textX + 1.0f, ImGui::GetItemRectMin().x - 6.0f * scale);
    }

    float const textY = origin.y + std::floor((height - fontSize) * 0.5f);
    float const bold  = 1.0f;
    drawList->PushClipRect({textX, origin.y}, {textRight, maximum.y}, true);
    drawList->AddText({textX, textY}, theme::kIconActive, title.data(), title.data() + title.size());
    drawList->AddText({textX + bold, textY}, theme::kIconActive, title.data(), title.data() + title.size());

    float x = textX + ImGui::CalcTextSize(title.data(), title.data() + title.size()).x + bold + 8.0f * scale;
    if (!options.badgeText.empty() && x < textRight) {
        StatusPillLayout const pillLayout = measureStatusPill(options.badgeText);
        float const            maxPillW   = std::max(1.0f, textRight - x);
        float const            pillW      = std::min(pillLayout.size.x, maxPillW);
        float const            pillY      = textY + std::floor((fontSize - pillLayout.size.y) * 0.5f);
        drawStatusPill(drawList, {x, pillY}, options.badgeText, options.badgeColor, maxPillW);
        x += pillW + 6.0f * scale;
    }
    if (!subtitle.empty() && (textRight - x) >= 24.0f * scale) {
        std::string const shown = ellipsizeToWidth(subtitle, textRight - x);
        drawList->AddText({x, textY}, theme::kTextDim, shown.c_str());
        // Compare the text: a cut can keep the byte count ("NVENC" and "NV" plus an ellipsis are both five bytes).
        if (shown != subtitle && ImGui::IsWindowHovered()
            && ImGui::IsMouseHoveringRect({x, textY}, {textRight, textY + fontSize})) {
            // Below the header line and inside the inspector, so it does not cover the side rail.
            float const left = ImGui::GetWindowPos().x + 4.0f * scale;
            widgets::hoverTooltipBelow(
                std::string(subtitle).c_str(),
                x,
                textY + fontSize + 4.0f * scale,
                left,
                ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 4.0f * scale
            );
        }
    }
    drawList->PopClipRect();

    ImGui::SetCursorScreenPos({origin.x, maximum.y});
    ImGui::Dummy({0.0f, 3.0f * scale});
}

bool switchRow(char const* id, std::string_view label, bool value, bool enabled, float height) {
    float const  scale  = uiScale();
    float const  h      = height > 0.0f ? height : ImGui::GetFrameHeight();
    float const  width  = std::round(26.0f * scale);
    float const  knobH  = std::round(14.0f * scale);
    ImVec2 const rowMin = ImGui::GetCursorScreenPos();
    float const  rowW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {rowW, h}) && enabled;
    bool const hovered = enabled && ImGui::IsItemHovered();
    ImGui::EndDisabled();
    int const    alpha = enabled ? 0xff : 0x66;
    auto* const  dl    = ImGui::GetWindowDrawList();
    ImVec2 const switchMin{rowMin.x + rowW - width, std::round(rowMin.y + (h - knobH) * 0.5f)};
    ImVec2 const switchMax{switchMin.x + width, switchMin.y + knobH};
    dl->PushClipRect(rowMin, {switchMin.x - 4.0f * scale, rowMin.y + h}, true);
    dl->AddText(
        {rowMin.x, std::round(rowMin.y + (h - ImGui::GetFontSize()) * 0.5f)},
        ImGui::GetColorU32(theme::withAlpha(theme::kText, alpha)),
        label.data(),
        label.data() + label.size()
    );
    dl->PopClipRect();
    ImU32 const track = value ? theme::kAccent : (hovered ? theme::kButtonSubtleHover : theme::kButtonSubtle);
    dl->AddRectFilled(switchMin, switchMax, ImGui::GetColorU32(theme::withAlpha(track, alpha)), knobH * 0.5f);
    dl->AddRect(
        switchMin,
        switchMax,
        ImGui::GetColorU32(theme::withAlpha(theme::kButtonSubtleBorder, alpha)),
        knobH * 0.5f
    );
    float const knobX = value ? switchMax.x - knobH * 0.5f : switchMin.x + knobH * 0.5f;
    dl->AddCircleFilled(
        {knobX, switchMin.y + knobH * 0.5f},
        knobH * 0.5f - 2.0f * scale,
        ImGui::GetColorU32(theme::withAlpha(theme::kText, alpha))
    );
    return clicked;
}

float inspectorHeaderIconSlotWidth(int buttonCount) {
    if (buttonCount <= 0) return 0.0f;
    return static_cast<float>(buttonCount) * metrics::iconButton()
         + static_cast<float>(buttonCount - 1) * ImGui::GetStyle().ItemSpacing.x;
}

void drawCardHeader(ImDrawList* drawList, ImVec2 cardMin, float cardMaxX, CardHeaderLook const& look) {
    float const scale      = uiScale();
    float const fontSize   = ImGui::GetFontSize();
    float const padX       = 8.0f * scale;
    float const rounding   = theme::kButtonRounding * scale;
    float const headerH    = metrics::cardHeader();
    float const headerMaxY = cardMin.y + headerH;
    ImU32 const headerBg   = look.hovered ? theme::kSectionHover : theme::kInspectorCardHeader;
    if (look.inChild) {
        drawList->AddRectFilled(
            {cardMin.x + 1.0f, cardMin.y + 1.0f},
            {cardMaxX - 1.0f, headerMaxY},
            headerBg,
            std::max(0.0f, rounding - 1.0f),
            ImDrawFlags_RoundCornersTop
        );
        drawList
            ->AddLine({cardMin.x + 1.0f, headerMaxY}, {cardMaxX - 1.0f, headerMaxY}, theme::kInspectorCardBorder, 1.0f);
    } else {
        drawList->AddRectFilled(cardMin, {cardMaxX, headerMaxY}, headerBg, rounding);
        drawList->AddRect(cardMin, {cardMaxX, headerMaxY}, theme::kInspectorCardBorder, rounding, 0, 1.0f);
    }

    float titleX = cardMin.x + padX;
    if (look.collapsible) {
        drawChevron(
            drawList,
            {cardMin.x + padX + 4.0f * scale, cardMin.y + headerH * 0.5f},
            3.0f * scale,
            look.open,
            look.hovered ? theme::kIconActive : theme::kTextDim,
            std::max(1.3f, 1.4f * scale)
        );
        titleX += 13.0f * scale;
    }

    // The editor loads a single weight, so the title gets its weight from a second pass one pixel to the right.
    char const* const title = look.title ? look.title : "";
    float const       bold  = 1.0f;
    float const       clipR = std::max(titleX + 1.0f, look.rightX);
    float const       textY = cardMin.y + std::floor((headerH - fontSize) * 0.5f);
    drawList->PushClipRect({titleX, cardMin.y}, {clipR, headerMaxY}, true);
    drawList->AddText({titleX, textY}, theme::kIconActive, title);
    drawList->AddText({titleX + bold, textY}, theme::kIconActive, title);
    if (!look.badge.empty()) {
        auto const width = [](std::string_view text) {
            return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
        };
        float const      badgeX = titleX + ImGui::CalcTextSize(title).x + bold + 6.0f * scale;
        float const      room   = clipR - badgeX;
        std::string_view badge  = look.badge;
        if (width(badge) > room && !look.badgeCompact.empty()) badge = look.badgeCompact;
        if (width(badge) <= room) {
            drawList->AddText({badgeX, textY}, theme::kTextDim, badge.data(), badge.data() + badge.size());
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
    float const padX     = 8.0f * scale;
    float const padY     = 6.0f * scale;
    float const rounding = theme::kButtonRounding * scale;
    float const headerH  = metrics::cardHeader();
    float const availW   = availContentWidth();

    ImGui::PushID(safeId);
    ImGuiID const stateId = ImGui::GetID("##card_open");
    ImGuiStorage* storage = ImGui::GetStateStorage();
    bool          open    = options.collapsible ? storage->GetBool(stateId, options.defaultOpen) : true;
    ImGui::PopID();

    auto const drawHeaderControls = [&](ImDrawList* drawList,
                                        ImVec2      cardMin,
                                        float       cardMaxX,
                                        float       headerMaxY,
                                        float       hitTopY,
                                        float       hitLeftX,
                                        float       hitRightX,
                                        bool        inChild) {
        float const switchW       = std::round(fontSize * 1.9f);
        float const switchH       = std::round(fontSize * 1.05f);
        float       rightX        = cardMaxX - padX;
        float       toggleHitMinX = hitRightX;
        ImVec2      switchMin{};
        if (options.toggleValue) {
            switchMin     = {rightX - switchW, cardMin.y + std::floor((headerH - switchH) * 0.5f)};
            toggleHitMinX = std::min(hitRightX, switchMin.x - 4.0f * scale);
            rightX        = switchMin.x - 6.0f * scale;
        }

        float const hitH          = std::max(1.0f, headerMaxY - hitTopY);
        float const headerBtnW    = std::max(1.0f, toggleHitMinX - hitLeftX);
        bool        headerHovered = false;
        ImGui::SetCursorScreenPos({hitLeftX, hitTopY});
        if (options.collapsible) {
            if (ImGui::InvisibleButton("##card_header", {headerBtnW, hitH})) {
                open = !open;
                storage->SetBool(stateId, open);
            }
            headerHovered = ImGui::IsItemHovered();
        } else {
            ImGui::Dummy({headerBtnW, hitH});
        }

        bool toggleHovered = false;
        if (options.toggleValue) {
            ImGui::SetCursorScreenPos({toggleHitMinX, hitTopY});
            ImGui::BeginDisabled(options.toggleDisabled);
            if (ImGui::InvisibleButton("##card_toggle", {std::max(1.0f, hitRightX - toggleHitMinX), hitH})) {
                *options.toggleValue = !(*options.toggleValue);
                if (options.toggleChanged) *options.toggleChanged = true;
            }
            toggleHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
            ImGui::EndDisabled();
        }

        CardHeaderLook look{};
        look.title       = safeTitle;
        look.badge       = options.badgeText ? std::string_view(options.badgeText) : std::string_view{};
        look.rightX      = rightX;
        look.collapsible = options.collapsible;
        look.open        = inChild;
        look.hovered     = headerHovered;
        look.inChild     = inChild;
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
    };

    if (!open) {
        ImVec2 const cardMin    = ImGui::GetCursorScreenPos();
        float const  cardMaxX   = cardMin.x + availW;
        float const  headerMaxY = cardMin.y + headerH;
        ImGui::PushID(safeId);
        drawHeaderControls(
            ImGui::GetWindowDrawList(),
            cardMin,
            cardMaxX,
            headerMaxY,
            cardMin.y,
            cardMin.x,
            cardMaxX,
            false
        );
        ImGui::PopID();
        return false;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kInspectorCard);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kInspectorCardBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {padX, padY});
    bool const childVisible = ImGui::BeginChild(
        safeId,
        {availW, 0.0f},
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    if (!childVisible) {
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        return false;
    }

    ImVec2 const cardMin    = ImGui::GetWindowPos();
    float const  cardW      = ImGui::GetWindowSize().x;
    float const  cardMaxX   = cardMin.x + cardW;
    float const  headerMaxY = cardMin.y + headerH;
    drawHeaderControls(
        ImGui::GetWindowDrawList(),
        cardMin,
        cardMaxX,
        headerMaxY,
        cardMin.y + 1.0f,
        cardMin.x + 1.0f,
        cardMaxX - 1.0f,
        true
    );

    ImGui::SetCursorScreenPos({cardMin.x + padX, headerMaxY});
    ImGui::Dummy({0.0f, std::max(0.0f, padY - ImGui::GetStyle().ItemSpacing.y)});
    ImGui::PushItemWidth(-FLT_MIN);
    return true;
}

void endCard() {
    ImGui::PopItemWidth();
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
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
    ImGui::GetWindowDrawList()->AddLine(origin, {origin.x + width, origin.y}, kFineDividerColor, 1.0f);
    ImGui::Dummy({0.0f, 6.0f * scale});
    ImGui::PushID("##DangerFooter");
}

void endDangerFooter() {
    ImGui::PopID();
    ImGui::Dummy({0.0f, 2.0f * uiScale()});
}

bool beginSection(char const* label, bool defaultOpen) {
    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (defaultOpen) flags |= ImGuiTreeNodeFlags_DefaultOpen;
    float const scale = uiScale();
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.0f * scale, 5.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Header, kSectionColor);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kSectionHoverColor);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, kSectionHoverColor);
    ImGui::PushStyleColor(ImGuiCol_Border, kFineDividerColor);
    bool const   open    = ImGui::TreeNodeEx(label, flags);
    ImVec2 const minimum = ImGui::GetItemRectMin();
    ImVec2 const maximum = ImGui::GetItemRectMax();
    float const  barW    = std::max(2.0f, 2.5f * scale);
    float const  insetY  = 4.0f * scale;
    ImGui::GetWindowDrawList()->AddRectFilled(
        {minimum.x + 2.5f * scale, minimum.y + insetY},
        {minimum.x + 2.5f * scale + barW, maximum.y - insetY},
        kSectionAccentColor,
        barW * 0.5f
    );
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(3);
    if (open) {
        ImGui::PushID(label);
        ImGui::Dummy({0.0f, 1.0f * scale});
    }
    return open;
}

void endSection() {
    ImGui::PopID();
    ImGui::Dummy({0.0f, 6.0f * uiScale()});
}

void textRow(char const* label, char const* value) {
    float const scale      = uiScale();
    float const startX     = ImGui::GetCursorPosX();
    float const width      = availContentWidth();
    float const labelWidth = std::clamp(width * 0.36f, 64.0f * scale, 136.0f * scale);
    float const textEndX   = startX + ImGui::CalcTextSize(label).x + 10.0f * scale;
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(std::max(startX + labelWidth, textEndX));
    ImGui::PushTextWrapPos(startX + width);
    ImGui::TextUnformatted(value);
    ImGui::PopTextWrapPos();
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
    float const scale = uiScale();
    ImGui::Dummy({0.0f, 2.0f * scale});
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    float const  width  = availContentWidth();
    ImGui::GetWindowDrawList()->AddLine(origin, {origin.x + width, origin.y}, kFineDividerColor, 1.0f);
    ImGui::Dummy({0.0f, 3.0f * scale});
}

bool actionButton(char const* label, bool enabled, ButtonVariant variant, char const* icon, char const* tooltip) {
    return drawStyledButton(buildButtonLabel(label, icon), -1.0f, enabled, variant, tooltip);
}

int actionButtonPair(ActionButtonSpec const& first, ActionButtonSpec const& second) {
    float const       scale       = uiScale();
    float const       gap         = 6.0f * scale;
    float const       availW      = availContentWidth();
    float const       halfW       = (availW - gap) * 0.5f;
    std::string const firstLabel  = buildButtonLabel(first.label, first.icon);
    std::string const secondLabel = buildButtonLabel(second.label, second.icon);
    float const       padX        = 16.0f * scale;
    float const       firstNeed   = ImGui::CalcTextSize(firstLabel.c_str(), nullptr, true).x + padX;
    float const       secondNeed  = ImGui::CalcTextSize(secondLabel.c_str(), nullptr, true).x + padX;

    int clicked = -1;
    if (firstNeed <= halfW && secondNeed <= halfW) {
        if (drawStyledButton(firstLabel, std::floor(halfW), first.enabled, first.variant, first.tooltip)) clicked = 0;
        ImGui::SameLine(0.0f, gap);
        if (drawStyledButton(secondLabel, -1.0f, second.enabled, second.variant, second.tooltip)) clicked = 1;
    } else {
        if (drawStyledButton(firstLabel, -1.0f, first.enabled, first.variant, first.tooltip)) clicked = 0;
        if (drawStyledButton(secondLabel, -1.0f, second.enabled, second.variant, second.tooltip)) clicked = 1;
    }
    return clicked;
}

bool choiceChip(char const* label, bool active, float width, ImU32 accent) {
    float const scale  = uiScale();
    float const height = std::round(ImGui::GetFontSize() + 8.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f * scale, 2.0f * scale});
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, theme::withAlpha(accent, 0x44));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::withAlpha(accent, 0x5c));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::withAlpha(accent, 0x72));
        ImGui::PushStyleColor(ImGuiCol_Border, accent);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kIconHighlight);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonActive);
        ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonSubtleBorder);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
    }
    bool const clicked = ImGui::Button(label, {(width < 0.0f) ? availContentWidth() : width, height});
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);
    return clicked;
}

namespace {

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

bool drawStepperGlyphButton(char const* id, ImVec2 pos, float size, bool isPlus, bool enabled, float scale) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = theme::kButton;
    ImU32 border = theme::kButtonBorder;
    ImU32 glyph  = theme::kIconActive;
    if (!enabled) {
        fill   = theme::withAlpha(theme::kButtonSubtle, 0x70);
        border = theme::withAlpha(theme::kButtonSubtleBorder, 0x60);
        glyph  = theme::withAlpha(theme::kTextDim, 0x60);
    } else if (held) {
        fill   = theme::kButtonActive;
        border = theme::kAccent;
        glyph  = theme::kIconHighlight;
    } else if (hovered) {
        fill   = theme::kButtonHover;
        border = theme::kButtonBorder;
        glyph  = theme::kIconHighlight;
    }

    auto*        dl       = ImGui::GetWindowDrawList();
    ImVec2 const maxPos   = {pos.x + size, pos.y + size};
    float const  rounding = theme::kButtonRounding * scale;
    dl->AddRectFilled(pos, maxPos, fill, rounding);
    dl->AddRect(pos, maxPos, border, rounding, 0, 1.0f);

    ImVec2 const center = {std::round(pos.x + size * 0.5f), std::round(pos.y + size * 0.5f)};
    float const  arm    = std::round(std::min(size * 0.22f, 7.0f * scale));
    float const  thick  = std::max(1.5f, 1.8f * scale);
    dl->AddLine({center.x - arm, center.y}, {center.x + arm, center.y}, glyph, thick);
    if (isPlus) {
        dl->AddLine({center.x, center.y - arm}, {center.x, center.y + arm}, glyph, thick);
    }
    return enabled && clicked;
}

bool drawSubtleResetIcon(
    char const* id,
    ImVec2      pos,
    float       size,
    bool        enabled,
    char const* tooltip,
    float       scale
) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();
    if (enabled && tooltip && *tooltip != '\0') widgets::itemTooltip(tooltip);

    auto*        dl       = ImGui::GetWindowDrawList();
    ImVec2 const maxPos   = {pos.x + size, pos.y + size};
    float const  rounding = theme::kFrameRounding * scale;
    if (enabled && (hovered || held)) {
        dl->AddRectFilled(pos, maxPos, held ? theme::kButtonSubtleActive : theme::kButtonSubtleHover, rounding);
        dl->AddRect(pos, maxPos, theme::kButtonSubtleBorder, rounding, 0, 1.0f);
    }
    ImU32 const iconCol = !enabled ? theme::withAlpha(theme::kTextDim, 0x48)
                                   : (hovered || held ? theme::kText : theme::kTextDim);
    widgets::drawIconAtCentre(dl, ICON_RESET, {pos.x + size * 0.5f, pos.y + size * 0.5f}, iconCol);
    return enabled && clicked;
}

bool drawDirectNumericEditPopup(
    float*      value,
    float       minVal,
    float       maxVal,
    float       clampedDefault,
    char const* fmt,
    bool        antiDriftTouch,
    float       scale,
    bool&       ended
) {
    float const popupMinW = antiDriftTouch ? std::max(196.0f * scale, 180.0f) : 164.0f * scale;
    if (!widgets::beginAnchoredPopup("##num-edit", popupMinW)) return false;

    bool        changed = false;
    float const btnH =
        antiDriftTouch ? std::max(std::round(44.0f * scale), std::round(metrics::activeTokens().minHitSizePx))
                       : std::round(theme::kControlHeight * scale);
    float const padY = std::max(3.0f * scale, std::floor((btnH - ImGui::GetFontSize()) * 0.5f));
    float const gap  = 6.0f * scale;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.0f * scale, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kFrameRounding * scale);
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

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);

    ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonSubtleHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonSubtleActive);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonSubtleBorder);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
    bool const resetClicked = ImGui::Button(ICON_RESET "##num-reset", {halfW, btnH});
    ImGui::PopStyleColor(5);

    ImGui::SameLine(0.0f, gap);

    ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonPrimary);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonPrimaryHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonPrimaryActive);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonPrimaryBorder);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kIconHighlight);
    bool const confirmClicked = ImGui::Button(ICON_CHECK "##num-ok", {std::max(1.0f, availW - halfW - gap), btnH});
    ImGui::PopStyleColor(5);

    ImGui::PopStyleVar(2);

    if (resetClicked) {
        if (std::abs(clampedDefault - *value) > 1e-6f) {
            *value  = clampedDefault;
            changed = true;
            ended   = true;
        }
        ImGui::CloseCurrentPopup();
    } else if (enterPressed || confirmClicked) {
        if (std::isfinite(sNumEditBuffer)) {
            float const clamped = std::clamp(sNumEditBuffer, minVal, maxVal);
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
    bool*       activeEditEnded
) {
    if (activeEditEnded) *activeEditEnded = false;
    if (!value || !std::isfinite(minVal) || !std::isfinite(maxVal) || minVal > maxVal) return false;

    float const       scale          = uiScale();
    float const       clampedDefault = std::clamp(defaultValue, minVal, maxVal);
    float const       safeStep       = (std::isfinite(step) && step > 0.0f)
                                         ? step
                                         : std::max(0.01f, (maxVal - minVal) * 0.01f);
    char const* const fmt            = (format && *format != '\0') ? format : "%.2f";
    float const       currentVal     = std::isfinite(*value) ? std::clamp(*value, minVal, maxVal) : clampedDefault;
    float const       resetEps       = std::max(1e-4f, safeStep * 0.05f);
    bool const        isModified     = std::abs(currentVal - clampedDefault) > resetEps;
    std::string const resetTooltip   = formatSliderValue(clampedDefault, fmt);
    char const* const safeLabel      = label ? label : "";

    bool changed = false;
    bool ended   = false;

    ImGui::PushID(id && *id != '\0' ? id : safeLabel);

    if (!antiDriftTouch) {
        // Pointer mode: crisp compact 1-line 28dp slider with Ctrl+Click / double-click entry and reset icon.
        float const  availW   = availContentWidth();
        float const  rowH     = std::round(theme::kControlHeight * scale);
        float const  gap      = 6.0f * scale;
        float const  resetW   = isModified ? rowH : 0.0f;
        float const  resetGap = isModified ? (4.0f * scale) : 0.0f;
        float const  labelW   = std::min(std::max(metrics::labelColumn(), availW * 0.30f), availW * 0.42f);
        float const  sliderW  = std::max(48.0f * scale, availW - labelW - gap - resetGap - resetW);
        ImVec2 const rowStart = ImGui::GetCursorScreenPos();
        auto*        dl       = ImGui::GetWindowDrawList();

        if (*safeLabel != '\0') {
            std::string const clipped = ellipsizeToWidth(safeLabel, std::max(1.0f, labelW - 2.0f * scale));
            float const       textY   = widgets::textYForCentre(rowStart.y + rowH * 0.5f, clipped.c_str());
            dl->AddText({rowStart.x, textY}, theme::kTextDim, clipped.c_str());
        }

        float const framePadY = std::max(2.0f * scale, std::floor((rowH - ImGui::GetFontSize()) * 0.5f));
        ImGui::SetCursorScreenPos({rowStart.x + labelW + gap, rowStart.y});
        ImGui::SetNextItemWidth(sliderW);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f * scale, framePadY});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kFrameRounding * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        if (ImGui::SliderFloat("##slider", value, minVal, maxVal, fmt, ImGuiSliderFlags_AlwaysClamp)) {
            if (std::isfinite(*value)) {
                *value  = std::clamp(*value, minVal, maxVal);
                changed = true;
            }
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            ended = true;
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            sNumEditBuffer = std::clamp(*value, minVal, maxVal);
            sNumEditFocus  = true;
            widgets::openAnchoredPopup("##num-edit");
        }
        ImGui::PopStyleVar(3);

        if (isModified) {
            ImVec2 const resetPos{rowStart.x + labelW + gap + sliderW + resetGap, rowStart.y};
            if (drawSubtleResetIcon("##reset", resetPos, rowH, true, resetTooltip.c_str(), scale)) {
                *value  = clampedDefault;
                changed = true;
                ended   = true;
            }
        }

        if (drawDirectNumericEditPopup(value, minVal, maxVal, clampedDefault, fmt, false, scale, ended)) {
            changed = true;
        }

        ImGui::SetCursorScreenPos({rowStart.x, rowStart.y + rowH});
        ImGui::Dummy({availW, 0.0f});
    } else {
        // Touch anti-drift mode: top label + tappable numeric pill + reset; bottom >=44dp [-] slider [+].
        float const availW = availContentWidth();
        float const gap    = 6.0f * scale;
        float const touchH = std::max(std::round(44.0f * scale), std::round(metrics::activeTokens().minHitSizePx));
        float const topH   = std::max(std::round(30.0f * scale), std::round(touchH * 0.78f));
        float const rowGap = 4.0f * scale;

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
            dl->AddText({topOrigin.x, textY}, theme::kText, clipped.c_str());
        }

        ImVec2 const pillMin{pillX, topOrigin.y};
        ImVec2 const pillMax{pillX + pillW, topOrigin.y + topH};
        ImGui::SetCursorScreenPos(pillMin);
        if (ImGui::InvisibleButton("##value-pill", {pillW, topH})) {
            sNumEditBuffer = std::clamp(shownVal, minVal, maxVal);
            sNumEditFocus  = true;
            widgets::openAnchoredPopup("##num-edit");
        }
        bool const pillHovered = ImGui::IsItemHovered();
        bool const pillActive  = ImGui::IsItemActive();
        float const pillRound  = topH * 0.5f;
        dl->AddRectFilled(
            pillMin,
            pillMax,
            pillActive ? theme::kButtonActive : (pillHovered ? theme::kButtonHover : theme::kInputBgActive),
            pillRound
        );
        dl->AddRect(
            pillMin,
            pillMax,
            (pillHovered || pillActive) ? theme::kAccent : theme::kButtonBorder,
            pillRound,
            0,
            1.0f
        );
        float const pillTextX = std::round(pillMin.x + (pillW - valueTextW) * 0.5f);
        float const pillTextY = widgets::textYForCentre(pillMin.y + topH * 0.5f, valueText.c_str());
        dl->PushClipRect({pillMin.x + 4.0f * scale, pillMin.y}, {pillMax.x - 4.0f * scale, pillMax.y}, true);
        dl->AddText({pillTextX, pillTextY}, theme::kIconHighlight, valueText.c_str());
        dl->PopClipRect();

        if (drawDirectNumericEditPopup(value, minVal, maxVal, clampedDefault, fmt, true, scale, ended)) {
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
            float const nextVal = std::clamp(currentVal - safeStep, minVal, maxVal);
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

        float const thumbR    = std::round(std::min(touchH * 0.23f, 10.0f * scale));
        float const railLeft  = trackMin.x + thumbR + 2.0f * scale;
        float const railRight = std::max(railLeft + 1.0f, trackMax.x - thumbR - 2.0f * scale);
        float const railSpan  = std::max(1.0f, railRight - railLeft);
        float const valueSpan = std::max(1e-6f, maxVal - minVal);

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
            (trackActive && sTouchDragId == trackId) ? sTouchDragValue : std::clamp(*value, minVal, maxVal);
        float const norm   = std::clamp((displayVal - minVal) / valueSpan, 0.0f, 1.0f);
        float const railH  = std::max(4.0f, std::round(6.0f * scale));
        float const railY  = std::round(trackMin.y + (touchH - railH) * 0.5f);
        float const thumbX = std::round(railLeft + norm * railSpan);
        float const thumbY = std::round(trackMin.y + touchH * 0.5f);

        dl->AddRectFilled({railLeft, railY}, {railRight, railY + railH}, theme::kInputBgActive, railH * 0.5f);
        dl->AddRect({railLeft, railY}, {railRight, railY + railH}, theme::kButtonSubtleBorder, railH * 0.5f, 0, 1.0f);
        if (thumbX > railLeft + 1.0f) {
            dl->AddRectFilled({railLeft, railY}, {thumbX, railY + railH}, theme::kAccent, railH * 0.5f);
        }
        if (trackActive) {
            dl->AddCircleFilled({thumbX, thumbY}, thumbR + 4.0f * scale, theme::withAlpha(theme::kAccent, 0x38), 20);
        }
        dl->AddCircleFilled(
            {thumbX, thumbY},
            thumbR,
            (trackActive || trackHovered) ? theme::kIconHighlight : theme::kText,
            20
        );
        dl->AddCircle(
            {thumbX, thumbY},
            thumbR,
            trackActive ? theme::kAccent : theme::kButtonBorder,
            20,
            std::max(1.2f, 1.5f * scale)
        );

        bool const canInc = currentVal < maxVal - 1e-6f;
        if (drawStepperGlyphButton("##inc", {incX, bottomOrigin.y}, stepW, true, canInc, scale)) {
            float const nextVal = std::clamp(currentVal + safeStep, minVal, maxVal);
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
