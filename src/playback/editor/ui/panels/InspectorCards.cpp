#include "InspectorCards.h"
#include "playback/editor/ui/components/TextWrap.h"

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/ui/foundation/Context.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string_view>

namespace playback::editor::ui {

namespace {

constexpr char const* kEllipsis = "...";

[[nodiscard]] bool isContinuation(char c) { return (static_cast<unsigned char>(c) & 0xc0) == 0x80; }

[[nodiscard]] float textWidth(std::string_view text) {
    return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

} // namespace

std::string ellipsizeEnd(std::string const& text, float maxWidth) {
    if (textWidth(text) <= maxWidth) return text;
    float const room = maxWidth - textWidth(kEllipsis);
    std::size_t end  = text.size();
    while (end > 0) {
        do --end;
        while (end > 0 && isContinuation(text[end]));
        if (textWidth(std::string_view(text).substr(0, end)) <= room) break;
    }
    return text.substr(0, end) + kEllipsis;
}

std::string ellipsizeMiddle(std::string const& text, float maxWidth) {
    if (textWidth(text) <= maxWidth) return text;
    float const      room = maxWidth - textWidth(kEllipsis);
    std::string_view view(text);
    std::size_t      head = text.size() / 2;
    std::size_t      tail = head;
    while (head > 0 || tail < text.size()) {
        // Drop from whichever side is longer so the start and the end both stay readable.
        if (head > text.size() - tail && head > 0) {
            do --head;
            while (head > 0 && isContinuation(text[head]));
        } else if (tail < text.size()) {
            do ++tail;
            while (tail < text.size() && isContinuation(text[tail]));
        } else {
            do --head;
            while (head > 0 && isContinuation(text[head]));
        }
        while (head > 0 && isContinuation(text[head])) --head;
        while (tail < text.size() && isContinuation(text[tail])) ++tail;
        if (textWidth(view.substr(0, head)) + textWidth(view.substr(tail)) <= room) break;
    }
    return std::string(view.substr(0, head)) + kEllipsis + std::string(view.substr(tail));
}

namespace {} // namespace

void drawFittedHint(std::string const& text, char const* tooltip) {
    // One line in the space left of the cursor; a cut line ends in an ellipsis and shows the whole text on hover.
    constexpr std::string_view kCut  = "\xE2\x80\xA6";
    float const                width = ImGui::GetContentRegionAvail().x;
    std::size_t                end   = text.size();
    bool const                 cut   = textWidth(text) > width;
    if (cut) {
        float const room = width - textWidth(kCut);
        while (end > 0) {
            do --end;
            while (end > 0 && isContinuation(text[end]));
            if (textWidth(std::string_view(text).substr(0, end)) <= room) break;
        }
    }
    std::string const shown = cut ? text.substr(0, end) + std::string(kCut) : text;
    ImGui::TextDisabled("%s", shown.c_str());
    if (cut && tooltip) {
        widgets::itemTooltip((text + "\n" + tooltip).c_str());
    } else if (cut || tooltip) {
        widgets::itemTooltip(cut ? text.c_str() : tooltip);
    }
}

void drawWrappedHint(std::string const& text) {
    // Breaks between CJK characters and whole Latin words, keeping brackets and punctuation with their neighbours.
    ImFont* const font    = ImGui::GetFont();
    float const   size    = ImGui::GetFontSize();
    float const   startX  = ImGui::GetCursorPosX();
    float const   width   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    auto const    measure = [&](std::string_view s) {
        return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.data(), s.data() + s.size()).x;
    };
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    bool first = true;
    for (auto const line : text_wrap::wrap(text, width, measure)) {
        // Continuation lines start where the first one did, such as a row's control column.
        if (!first) ImGui::SetCursorPosX(startX);
        first = false;
        ImGui::TextUnformatted(text.data() + line.begin, text.data() + line.end);
    }
    ImGui::PopStyleColor();
}

void drawNoticeLine(std::string const& text, ImU32 color, char const* icon) {
    ImGui::PushTextWrapPos(0.0f);
    if (icon && *icon != '\0') {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s  %s", icon, text.c_str());
    } else {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", text.c_str());
    }
    ImGui::PopTextWrapPos();
}

bool beginCollapsibleCard(CollapsibleCardSpec const& spec, bool& open, bool* actionClicked) {
    if (actionClicked) *actionClicked = false;
    float const scale    = metrics::scale();
    float const fontSize = ImGui::GetFontSize();
    float const padX     = 10.0f * scale;
    float const padY     = 8.0f * scale;
    float const rounding = theme::kButtonRounding * scale;
    float const headerH  = metrics::cardHeader();
    float const availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    char const* title    = spec.title ? spec.title : "";

    auto const drawHeader = [&](ImVec2 cardMin, float cardMaxX, bool inChild) {
        ImDrawList* drawList   = ImGui::GetWindowDrawList();
        float const inset      = inChild ? 1.0f : 0.0f;
        float       rightX     = cardMaxX - padX;
        float       headerHitR = cardMaxX - inset;

        bool       actionHovered = false;
        float      actionX       = rightX;
        bool const hasAction     = spec.actionLabel && *spec.actionLabel != '\0';
        if (hasAction) {
            float const textW = ImGui::CalcTextSize(spec.actionLabel).x;
            actionX           = rightX - textW;
            float const hitX  = actionX - 4.0f * scale;
            ImGui::SetCursorScreenPos({hitX, cardMin.y + inset});
            ImGui::BeginDisabled(!spec.actionEnabled);
            if (ImGui::InvisibleButton("##card_action", {std::max(1.0f, cardMaxX - inset - hitX), headerH - inset})
                && actionClicked) {
                *actionClicked = true;
            }
            actionHovered = spec.actionEnabled && ImGui::IsItemHovered();
            if (!spec.actionEnabled && spec.actionDisabledTooltip
                && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                drawSideTooltip(spec.actionDisabledTooltip, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
            }
            ImGui::EndDisabled();
            headerHitR = hitX;
            rightX     = actionX - 8.0f * scale;
        }

        bool   switchHovered = false;
        ImVec2 switchMin{};
        ImVec2 switchMax{};
        if (spec.switchValue) {
            float const switchW = std::round(26.0f * scale);
            float const switchH = std::round(14.0f * scale);
            switchMin           = {rightX - switchW, cardMin.y + std::floor((headerH - switchH) * 0.5f)};
            switchMax           = {rightX, switchMin.y + switchH};
            ImGui::SetCursorScreenPos({switchMin.x - 4.0f * scale, cardMin.y + inset});
            ImGui::BeginDisabled(!spec.switchEnabled);
            if (ImGui::InvisibleButton("##card_switch", {switchW + 8.0f * scale, headerH - inset})) {
                *spec.switchValue = !*spec.switchValue;
            }
            switchHovered = spec.switchEnabled && ImGui::IsItemHovered();
            ImGui::EndDisabled();
            headerHitR = std::min(headerHitR, switchMin.x - 4.0f * scale);
            rightX     = switchMin.x - 8.0f * scale;
        }

        ImGui::SetCursorScreenPos({cardMin.x + inset, cardMin.y + inset});
        if (ImGui::InvisibleButton(
                "##card_header",
                {std::max(1.0f, headerHitR - cardMin.x - inset), headerH - inset}
            )) {
            open = !open;
        }
        bool const headerHovered = ImGui::IsItemHovered();

        property::CardHeaderLook look{};
        look.title        = title;
        look.badge        = spec.badge;
        look.badgeCompact = spec.badgeCompact;
        look.rightX       = rightX;
        look.open         = open;
        look.hovered      = headerHovered;
        look.inChild      = inChild;
        property::drawCardHeader(drawList, cardMin, cardMaxX, look);
        if (spec.switchValue) {
            float const switchH = switchMax.y - switchMin.y;
            bool const  on      = *spec.switchValue;
            int const   alpha   = spec.switchEnabled ? 0xff : 0x66;
            ImU32 const track =
                on ? theme::kAccent : (switchHovered ? theme::kButtonSubtleHover : theme::kButtonSubtle);
            drawList->AddRectFilled(switchMin, switchMax, theme::withAlpha(track, alpha), switchH * 0.5f);
            drawList
                ->AddRect(switchMin, switchMax, theme::withAlpha(theme::kButtonSubtleBorder, alpha), switchH * 0.5f);
            float const knobX = on ? switchMax.x - switchH * 0.5f : switchMin.x + switchH * 0.5f;
            drawList->AddCircleFilled(
                {knobX, switchMin.y + switchH * 0.5f},
                switchH * 0.5f - 2.0f * scale,
                theme::withAlpha(theme::kText, alpha)
            );
        }

        if (hasAction) {
            ImU32 const actionColor = !spec.actionEnabled ? theme::withAlpha(theme::kAccent, 0x66)
                                    : actionHovered       ? theme::kAccentHover
                                                          : theme::kAccent;
            float const textY       = cardMin.y + std::floor((headerH - fontSize) * 0.5f);
            drawList->AddText({actionX, textY}, actionColor, spec.actionLabel);
        }
    };

    ImGui::PushID(spec.id);
    if (!open) {
        ImVec2 const cardMin = ImGui::GetCursorScreenPos();
        drawHeader(cardMin, cardMin.x + availW, false);
        ImGui::SetCursorScreenPos(cardMin);
        ImGui::Dummy({availW, headerH});
        ImGui::PopID();
        return false;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kInspectorCard);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kInspectorCardBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {padX, padY});
    bool const visible = ImGui::BeginChild(
        "##card",
        {availW, 0.0f},
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    if (!visible) {
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ImGui::PopID();
        return false;
    }
    ImVec2 const cardMin = ImGui::GetWindowPos();
    drawHeader(cardMin, cardMin.x + ImGui::GetWindowSize().x, true);
    ImGui::SetCursorScreenPos({cardMin.x + padX, cardMin.y + headerH});
    ImGui::Dummy({0.0f, std::max(0.0f, padY - ImGui::GetStyle().ItemSpacing.y)});
    ImGui::PushItemWidth(-FLT_MIN);
    return true;
}

void endCollapsibleCard() {
    ImGui::PopItemWidth();
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::PopID();
}

void drawSideTooltip(char const* text, ImVec2 anchorMin, ImVec2 anchorMax) {
    if (!text || !metrics::activeUiMetrics().enableHoverTooltips) return;
    float const  scale    = metrics::scale();
    ImVec2 const pad      = {6.0f * scale, 4.0f * scale};
    ImVec2 const textSize = ImGui::CalcTextSize(text);
    ImVec2 const size{textSize.x + pad.x * 2.0f, textSize.y + pad.y * 2.0f};
    float const  gap   = 4.0f * scale;
    float const  leftX = ImGui::GetWindowPos().x;
    core::ui::RectF safeRect = core::ui::computeSafeRect(playback::ui::ctx().displayMetrics);
    if (safeRect.empty()) {
        ImVec2 const ds = ImGui::GetIO().DisplaySize;
        safeRect        = {0.0f, 0.0f, ds.x, ds.y};
    }
    ImVec2 origin{anchorMin.x - gap - size.x, std::round((anchorMin.y + anchorMax.y - size.y) * 0.5f)};
    if (origin.x < leftX) {
        // Above the anchor, kept inside the window, or inside the safe area when wider than the window (a UUID).
        float const rightX = leftX + ImGui::GetWindowWidth();
        float const x      = std::min(std::max(leftX, anchorMax.x - size.x), rightX - size.x);
        origin             = {x, anchorMin.y - gap - size.y};
    }
    float const minX = safeRect.x;
    float const maxX = std::max(minX, safeRect.right() - size.x);
    float const minY = safeRect.y;
    float const maxY = std::max(minY, safeRect.bottom() - size.y);
    origin.x         = std::clamp(origin.x, minX, maxX);
    origin.y         = std::clamp(origin.y, minY, maxY);

    auto*        drawList = ImGui::GetForegroundDrawList();
    ImVec2 const max{origin.x + size.x, origin.y + size.y};
    float const  shadow = 3.0f * scale;
    drawList->AddRectFilled(
        {origin.x + shadow * 0.5f, origin.y + shadow},
        {max.x + shadow * 0.5f, max.y + shadow},
        theme::kTooltipShadow,
        theme::kFrameRounding * 2.0f
    );
    drawList->AddRectFilled(origin, max, theme::kTooltipBg, theme::kFrameRounding * 2.0f);
    drawList->AddRect(origin, max, theme::kTooltipBorder, theme::kFrameRounding * 2.0f);
    drawList->AddText({origin.x + pad.x, origin.y + pad.y}, theme::kText, text);
}

} // namespace playback::editor::ui
