#include "InspectorCards.h"

#include "playback/editor/ui/EditorTheme.h"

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

namespace {

// Closing punctuation that must not start a wrapped line.
[[nodiscard]] bool startsWithClosingPunctuation(std::string_view text) {
    for (std::string_view const mark :
         {"。", "，", "、", "；", "：", "！", "？", "）", "」", "』", "》", ".", ",", ";", ":", "!", "?", ")"}) {
        if (text.starts_with(mark)) return true;
    }
    return false;
}

} // namespace

void drawWrappedHint(std::string const& text) {
    // Wraps by width like ImGui, but pulls the last character down when a line would start with punctuation.
    ImFont* const font  = ImGui::GetFont();
    float const   size  = ImGui::GetFontSize();
    float const   startX = ImGui::GetCursorPosX();
    float const   width  = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    char const*   line   = text.c_str();
    char const*   end   = line + text.size();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    while (line < end) {
        char const* cut = font->CalcWordWrapPosition(size, line, end, width);
        if (cut <= line) {
            cut = line + 1;
            while (cut < end && isContinuation(*cut)) ++cut;
        }
        if (cut < end && startsWithClosingPunctuation(std::string_view(cut, static_cast<std::size_t>(end - cut)))) {
            char const* back = cut - 1;
            while (back > line && isContinuation(*back)) --back;
            if (back > line) cut = back;
        }
        char const* lineEnd = cut;
        while (lineEnd > line && (lineEnd[-1] == ' ' || lineEnd[-1] == '\n')) --lineEnd;
        // Continuation lines start where the first one did, such as a row's control column.
        if (line != text.c_str()) ImGui::SetCursorPosX(startX);
        ImGui::TextUnformatted(line, lineEnd);
        line = cut;
        while (line < end && (*line == ' ' || *line == '\n')) ++line;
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
    float const padX     = 8.0f * scale;
    float const padY     = 6.0f * scale;
    float const rounding = theme::kButtonRounding * scale;
    float const headerH  = std::round(fontSize + 12.0f * scale);
    float const availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    char const* title    = spec.title ? spec.title : "";

    auto const drawHeader = [&](ImVec2 cardMin, float cardMaxX, bool inChild) {
        ImDrawList* drawList   = ImGui::GetWindowDrawList();
        float const inset      = inChild ? 1.0f : 0.0f;
        float const headerMaxY = cardMin.y + headerH;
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

        ImU32 const headerBg = headerHovered ? theme::kSectionHover : theme::kInspectorCardHeader;
        if (inChild) {
            drawList->AddRectFilled(
                {cardMin.x + 1.0f, cardMin.y + 1.0f},
                {cardMaxX - 1.0f, headerMaxY},
                headerBg,
                std::max(0.0f, rounding - 1.0f),
                ImDrawFlags_RoundCornersTop
            );
            drawList->AddLine(
                {cardMin.x + 1.0f, headerMaxY},
                {cardMaxX - 1.0f, headerMaxY},
                theme::kInspectorCardBorder,
                1.0f
            );
        } else {
            drawList->AddRectFilled(cardMin, {cardMaxX, headerMaxY}, headerBg, rounding);
            drawList->AddRect(cardMin, {cardMaxX, headerMaxY}, theme::kInspectorCardBorder, rounding, 0, 1.0f);
        }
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

        float const  textY = cardMin.y + std::floor((headerH - fontSize) * 0.5f);
        ImVec2 const chevron{cardMin.x + padX + 4.0f * scale, cardMin.y + headerH * 0.5f};
        float const  r         = 3.0f * scale;
        float const  thickness = std::max(1.3f, 1.4f * scale);
        ImU32 const  caret     = headerHovered ? theme::kIconActive : theme::kTextDim;
        if (open) {
            ImVec2 const points[]{
                {chevron.x - r, chevron.y - r * 0.5f},
                {chevron.x,     chevron.y + r * 0.5f},
                {chevron.x + r, chevron.y - r * 0.5f}
            };
            drawList->AddPolyline(points, 3, caret, ImDrawFlags_None, thickness);
        } else {
            ImVec2 const points[]{
                {chevron.x - r * 0.5f, chevron.y - r},
                {chevron.x + r * 0.5f, chevron.y    },
                {chevron.x - r * 0.5f, chevron.y + r}
            };
            drawList->AddPolyline(points, 3, caret, ImDrawFlags_None, thickness);
        }

        if (hasAction) {
            ImU32 const actionColor = !spec.actionEnabled ? theme::withAlpha(theme::kAccent, 0x66)
                                    : actionHovered       ? theme::kAccentHover
                                                          : theme::kAccent;
            drawList->AddText({actionX, textY}, actionColor, spec.actionLabel);
        }

        float const titleX = cardMin.x + padX + 13.0f * scale;
        float const clipR  = std::max(titleX + 1.0f, rightX);
        drawList->PushClipRect({titleX, cardMin.y}, {clipR, headerMaxY}, true);
        drawList->AddText({titleX, textY}, theme::kIconActive, title);
        if (!spec.badge.empty()) {
            float const        badgeX = titleX + ImGui::CalcTextSize(title).x + 6.0f * scale;
            float const        room   = clipR - badgeX;
            std::string        badge  = spec.badge;
            if (ImGui::CalcTextSize(badge.c_str()).x > room && !spec.badgeCompact.empty()) badge = spec.badgeCompact;
            if (ImGui::CalcTextSize(badge.c_str()).x > room) badge = ellipsizeEnd(badge, room);
            if (!badge.empty() && ImGui::CalcTextSize(badge.c_str()).x <= room) {
                drawList->AddText({badgeX, textY}, theme::kTextDim, badge.c_str());
            }
        }
        drawList->PopClipRect();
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
    float const  scale    = metrics::scale();
    ImVec2 const pad      = {6.0f * scale, 4.0f * scale};
    ImVec2 const textSize = ImGui::CalcTextSize(text);
    ImVec2 const size{textSize.x + pad.x * 2.0f, textSize.y + pad.y * 2.0f};
    float const  gap   = 4.0f * scale;
    float const  leftX = ImGui::GetWindowPos().x;
    ImVec2       origin{anchorMin.x - gap - size.x, std::round((anchorMin.y + anchorMax.y - size.y) * 0.5f)};
    if (origin.x < leftX) origin = {std::max(leftX, anchorMax.x - size.x), anchorMin.y - gap - size.y};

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
