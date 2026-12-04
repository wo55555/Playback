#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/components/PopupEscape.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/iconfont.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <optional>
#include <string>
#include <unordered_map>

namespace playback::editor::ui::widgets {

using namespace playback::i18n::literals;

namespace {

// The icon glyphs live in the 3-byte UTF-8 range; ImGui's own decoder is internal-only.
[[nodiscard]] std::optional<unsigned int> decodeUtf8(char const* text, int& length) {
    length = 1;
    if (!text || *text == '\0') return std::nullopt;
    auto const* bytes = reinterpret_cast<unsigned char const*>(text);
    if (bytes[0] < 0x80) return bytes[0];
    if ((bytes[0] & 0xE0) == 0xC0 && (bytes[1] & 0xC0) == 0x80) {
        length = 2;
        return static_cast<unsigned int>((bytes[0] & 0x1F) << 6 | (bytes[1] & 0x3F));
    }
    if ((bytes[0] & 0xF0) == 0xE0 && (bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80) {
        length = 3;
        return static_cast<unsigned int>((bytes[0] & 0x0F) << 12 | (bytes[1] & 0x3F) << 6 | (bytes[2] & 0x3F));
    }
    if ((bytes[0] & 0xF8) == 0xF0 && (bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80
        && (bytes[3] & 0xC0) == 0x80) {
        length = 4;
        return static_cast<unsigned int>(
            (bytes[0] & 0x07) << 18 | (bytes[1] & 0x3F) << 12 | (bytes[2] & 0x3F) << 6 | (bytes[3] & 0x3F)
        );
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<unsigned int> decodeUtf8(char const* text) {
    int length = 1;
    return decodeUtf8(text, length);
}

struct InkBounds {
    float y0;
    float y1;
};

// Union of glyph ink over a run; CJK ideographs sit below the Latin cap height that 'H' alone reports.
[[nodiscard]] std::optional<InkBounds> textInkBounds(char const* text) {
    if (!text) return std::nullopt;
    ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(ImGui::GetFontSize());
    if (!baked) return std::nullopt;
    std::optional<InkBounds> bounds;
    for (char const* cursor = text; *cursor != '\0';) {
        int        length     = 1;
        auto const codepoint  = decodeUtf8(cursor, length);
        cursor               += length;
        if (!codepoint || *codepoint == ' ') continue;
        ImFontGlyph const* glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint));
        if (!glyph || !glyph->Visible) continue;
        if (!bounds) bounds = InkBounds{glyph->Y0, glyph->Y1};
        else {
            bounds->y0 = std::min(bounds->y0, glyph->Y0);
            bounds->y1 = std::max(bounds->y1, glyph->Y1);
        }
    }
    return bounds;
}

} // namespace

std::string formatTick(int tick) {
    char value[32]{};
    tick                   = std::max(0, tick);
    int const totalSeconds = tick / kTicksPerSecond;
    int const centiseconds = tick % kTicksPerSecond * (100 / kTicksPerSecond);
    std::snprintf(value, sizeof(value), "%02d:%02d.%02d", totalSeconds / 60, totalSeconds % 60, centiseconds);
    return value;
}

std::string formatTickCompact(int tick) {
    char value[32]{};
    tick                   = std::max(0, tick);
    int const totalSeconds = tick / kTicksPerSecond;
    std::snprintf(value, sizeof(value), "%d:%02d", totalSeconds / 60, totalSeconds % 60);
    return value;
}

float iconButtonSize() { return metrics::iconButton(); }

float iconGlyphSize() { return metrics::iconGlyph(); }

void toolbarDivider(ImDrawList* drawList, float x, float rowTop, float rowHeight) {
    float const height = std::min(metrics::toolbarDivider(), rowHeight);
    float const top    = std::round(rowTop + (rowHeight - height) * 0.5f);
    drawList->AddLine({x, top}, {x, top + height}, theme::kToolbarDivider, 1.0f);
}

void itemTooltip(char const* text) {
    if (!metrics::activeTokens().enableHoverTooltips) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    hoverTooltip(text);
}

static void drawTooltipBox(char const* text, ImVec2 origin, ImVec2 size, float wrapWidth);

void hoverTooltip(char const* text) {
    if (!text || !metrics::activeTokens().enableHoverTooltips) return;

    // Panels are separate windows, so a real tooltip window can land behind one; this list draws last.
    ImVec2 const pad     = {6.0f * metrics::scale(), 4.0f * metrics::scale()};
    ImVec2 const display = ImGui::GetIO().DisplaySize;
    // Long hints wrap into a paragraph rather than one line wider than the screen.
    float const  wrapWidth = std::max(1.0f, std::min(metrics::font() * 26.0f, display.x - pad.x * 4.0f));
    ImVec2 const textSize  = ImGui::CalcTextSize(text, nullptr, false, wrapWidth);
    ImVec2 const mouse     = ImGui::GetMousePos();
    float const  width     = textSize.x + pad.x * 2.0f;
    float const  height    = textSize.y + pad.y * 2.0f;
    float const  offset    = 16.0f * metrics::scale();
    ImVec2       origin{mouse.x + offset, mouse.y + offset};
    if (origin.x + width > display.x) origin.x = std::max(0.0f, mouse.x - width - offset * 0.5f);
    if (origin.y + height > display.y) origin.y = std::max(0.0f, mouse.y - height - offset * 0.5f);
    drawTooltipBox(text, origin, {width, height}, wrapWidth);
}

void hoverTooltipBelow(char const* text, float startX, float top, float left, float right) {
    if (!text || !metrics::activeTokens().enableHoverTooltips) return;

    ImVec2 const pad       = {6.0f * metrics::scale(), 4.0f * metrics::scale()};
    float const  wrapWidth = std::max(1.0f, std::min(metrics::font() * 26.0f, right - left - pad.x * 2.0f));
    ImVec2 const textSize  = ImGui::CalcTextSize(text, nullptr, false, wrapWidth);
    float const  width     = textSize.x + pad.x * 2.0f;
    float const  x         = std::max(left, std::min(startX, right - width));
    drawTooltipBox(text, {x, top}, {width, textSize.y + pad.y * 2.0f}, wrapWidth);
}

static void drawTooltipBox(char const* text, ImVec2 origin, ImVec2 size, float wrapWidth) {
    ImVec2 const pad = {6.0f * metrics::scale(), 4.0f * metrics::scale()};
    // Lifted well above the panel greys with a shadow: at kBgHeader the box vanished against the panels.
    auto*        drawList = ImGui::GetForegroundDrawList();
    ImVec2 const max{origin.x + size.x, origin.y + size.y};
    float const  shadow = 3.0f * metrics::scale();
    drawList->AddRectFilled(
        {origin.x + shadow * 0.5f, origin.y + shadow},
        {max.x + shadow * 0.5f, max.y + shadow},
        theme::kTooltipShadow,
        theme::kFrameRounding * 2.0f
    );
    drawList->AddRectFilled(origin, max, theme::kTooltipBg, theme::kFrameRounding * 2.0f);
    drawList->AddRect(origin, max, theme::kTooltipBorder, theme::kFrameRounding * 2.0f);
    drawList->AddText(nullptr, 0.0f, {origin.x + pad.x, origin.y + pad.y}, theme::kText, text, nullptr, wrapWidth);
}

namespace {

struct ButtonFrame {
    ImVec2 origin;
    float  size;
    bool   clicked;
    ImU32  color;
};

// Square hit box with the shared hover/held/active fill; callers only add the glyph on top.
ButtonFrame squareButton(char const* id, bool enabled, bool active) {
    ButtonFrame frame{};
    frame.size   = iconButtonSize();
    frame.origin = ImGui::GetCursorScreenPos();

    ImGui::BeginDisabled(!enabled);
    frame.clicked      = ImGui::InvisibleButton(id, {frame.size, frame.size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = active ? theme::withAlpha(theme::kAccent, 0x48) : IM_COL32(0, 0, 0, 0);
    ImU32 border = active ? theme::withAlpha(theme::kAccent, 0x98) : IM_COL32(0, 0, 0, 0);
    if (enabled && held) {
        fill   = active ? theme::kAccent : theme::kButtonActive;
        border = active ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    } else if (enabled && hovered) {
        fill   = active ? theme::withAlpha(theme::kAccent, 0x70) : theme::withAlpha(theme::kButtonHover, 0xb0);
        border = active ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    }

    float const rounding = theme::kButtonRounding * metrics::scale();
    ImVec2 const maxPos{frame.origin.x + frame.size, frame.origin.y + frame.size};
    auto*        drawList = ImGui::GetWindowDrawList();
    if ((fill & IM_COL32_A_MASK) != 0) {
        drawList->AddRectFilled(frame.origin, maxPos, fill, rounding);
    }
    if ((border & IM_COL32_A_MASK) != 0) {
        drawList->AddRect(frame.origin, maxPos, border, rounding, 0, 1.0f);
    }
    frame.color = !enabled ? theme::kTextDim : (hovered || active) ? theme::kIconHighlight : theme::kIconInactive;
    return frame;
}

// ImGui::Button centres by advance width, which drifts for monospaced icon glyphs.
bool iconButtonImpl(char const* id, char const* icon, char const* tooltip, bool enabled, bool active) {
    ButtonFrame const frame = squareButton(id, enabled, active);
    drawIconCentred(ImGui::GetWindowDrawList(), icon, frame.origin, frame.size, frame.color);
    itemTooltip(tooltip);
    return frame.clicked;
}

// Play-style triangles: the centroid, not the bounding box, is what the eye reads as the centre.
void addTriangle(
    ImDrawList*   drawList,
    ImVec2 const& c,
    float         left,
    float         right,
    float         h,
    bool          pointsRight,
    ImU32         color
) {
    if (pointsRight) {
        drawList->AddTriangleFilled({c.x + left, c.y - h}, {c.x + left, c.y + h}, {c.x + right, c.y}, color);
    } else {
        drawList->AddTriangleFilled({c.x + right, c.y - h}, {c.x + right, c.y + h}, {c.x + left, c.y}, color);
    }
}

void addBar(ImDrawList* drawList, ImVec2 const& c, float left, float right, float h, ImU32 color) {
    float const rounding = (right - left) * 0.35f;
    drawList->AddRectFilled({c.x + left, c.y - h}, {c.x + right, c.y + h}, color, rounding);
}

} // namespace

float textOffsetInBox(float boxHeight) {
    float const fontSize = ImGui::GetFontSize();
    if (ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(fontSize)) {
        if (ImFontGlyph const* cap = baked->FindGlyphNoFallback('H')) {
            return std::floor((boxHeight - (cap->Y0 + cap->Y1)) * 0.5f + 0.5f);
        }
    }
    return std::floor((boxHeight - fontSize) * 0.5f + 0.5f);
}

float textOffsetInBox(float boxHeight, char const* text) {
    if (auto const ink = textInkBounds(text)) return std::floor((boxHeight - (ink->y0 + ink->y1)) * 0.5f + 0.5f);
    return textOffsetInBox(boxHeight);
}

float textYForCentre(float centreY, char const* text) {
    if (auto const ink = textInkBounds(text)) return std::floor(centreY - (ink->y0 + ink->y1) * 0.5f + 0.5f);
    return std::floor(centreY - ImGui::GetFontSize() * 0.5f + 0.5f);
}

float textInkCentre(float drawY, char const* text) {
    // Optical centre is the middle of the x-height nudged down; ascenders pull the ink box too high.
    if (ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(ImGui::GetFontSize())) {
        if (ImFontGlyph const* x = baked->FindGlyphNoFallback('x')) {
            return drawY + (x->Y0 + x->Y1) * 0.5f + (x->Y1 - x->Y0) * 0.14f;
        }
    }
    if (auto const ink = textInkBounds(text)) return drawY + (ink->y0 + ink->y1) * 0.5f;
    return drawY + ImGui::GetFontSize() * 0.5f;
}

void drawVectorIcon(ImDrawList* drawList, ImVec2 const& centre, float boxSize, ImU32 color, VectorIcon icon) {
    // Tuned to land at the same ink height as the Lucide glyphs beside them.
    float const h      = boxSize * 0.285f;
    float const stroke = std::max(1.5f, boxSize * 0.045f);
    switch (icon) {
    case VectorIcon::Play:
        addTriangle(drawList, centre, -h * 0.62f, h * 1.24f, h, true, color);
        break;
    case VectorIcon::Pause:
        addBar(drawList, centre, -h * 0.9f, -h * 0.3f, h, color);
        addBar(drawList, centre, h * 0.3f, h * 0.9f, h, color);
        break;
    case VectorIcon::StepBack:
        addTriangle(drawList, centre, -h * 1.15f, -h * 0.05f, h * 0.85f, false, color);
        addTriangle(drawList, centre, h * 0.05f, h * 1.15f, h * 0.85f, false, color);
        break;
    case VectorIcon::StepForward:
        addTriangle(drawList, centre, -h * 1.15f, -h * 0.05f, h * 0.85f, true, color);
        addTriangle(drawList, centre, h * 0.05f, h * 1.15f, h * 0.85f, true, color);
        break;
    case VectorIcon::SkipStart:
        addBar(drawList, centre, -h * 1.15f, -h * 0.75f, h, color);
        addTriangle(drawList, centre, -h * 0.5f, h * 1.15f, h, false, color);
        break;
    case VectorIcon::SkipEnd:
        addTriangle(drawList, centre, -h * 1.15f, h * 0.5f, h, true, color);
        addBar(drawList, centre, h * 0.75f, h * 1.15f, h, color);
        break;
    case VectorIcon::Maximize: {
        float const r = h * 0.95f;
        drawList->AddRect({centre.x - r, centre.y - r}, {centre.x + r, centre.y + r}, color, stroke, 0, stroke);
        break;
    }
    case VectorIcon::Restore: {
        // Two offset frames, the front one filled so the overlap reads as depth rather than a grid.
        float const r = h * 0.7f;
        float const o = h * 0.35f;
        drawList->AddRect(
            {centre.x - r + o, centre.y - r - o},
            {centre.x + r + o, centre.y + r - o},
            color,
            stroke,
            0,
            stroke
        );
        drawList->AddRectFilled(
            {centre.x - r - o, centre.y - r + o},
            {centre.x + r - o, centre.y + r + o},
            theme::kBgHeader,
            stroke
        );
        drawList->AddRect(
            {centre.x - r - o, centre.y - r + o},
            {centre.x + r - o, centre.y + r + o},
            color,
            stroke,
            0,
            stroke
        );
        break;
    }
    case VectorIcon::SelectCursor: {
        // Classic diagonal pointer split into convex primitives so the inner notch has zero concave artifacts.
        ImVec2 const tip{centre.x - h * 0.62f, centre.y - h * 0.95f};
        ImVec2 const leftBottom{centre.x - h * 0.62f, centre.y + h * 0.72f};
        ImVec2 const notch{centre.x - h * 0.14f, centre.y + h * 0.30f};
        ImVec2 const tailLeft{centre.x + h * 0.18f, centre.y + h * 0.98f};
        ImVec2 const tailRight{centre.x + h * 0.44f, centre.y + h * 0.86f};
        ImVec2 const innerRight{centre.x + h * 0.12f, centre.y + h * 0.20f};
        ImVec2 const rightWing{centre.x + h * 0.72f, centre.y + h * 0.20f};
        drawList->AddTriangleFilled(tip, notch, leftBottom, color);
        drawList->AddTriangleFilled(tip, innerRight, notch, color);
        drawList->AddTriangleFilled(tip, rightWing, innerRight, color);
        drawList->AddQuadFilled(notch, innerRight, tailRight, tailLeft, color);
        break;
    }
    case VectorIcon::BoxSelect: {
        // Dashed marquee selection box with subtle interior fill, L-shaped corners, and centered side dashes.
        float const r         = h * 0.84f;
        float const minX      = centre.x - r;
        float const maxX      = centre.x + r;
        float const minY      = centre.y - r;
        float const maxY      = centre.y + r;
        float const leg       = r * 0.48f;
        float const dashHalf  = r * 0.15f;
        ImU32 const fillAlpha = std::min<ImU32>(0x24u, ((color >> IM_COL32_A_SHIFT) & 0xffu) / 5u);
        drawList->AddRectFilled({minX, minY}, {maxX, maxY}, theme::withAlpha(color, static_cast<int>(fillAlpha)));
        ImVec2 const tl[]{
            {minX,       minY + leg},
            {minX,       minY      },
            {minX + leg, minY      }
        };
        ImVec2 const tr[]{
            {maxX - leg, minY      },
            {maxX,       minY      },
            {maxX,       minY + leg}
        };
        ImVec2 const br[]{
            {maxX,       maxY - leg},
            {maxX,       maxY      },
            {maxX - leg, maxY      }
        };
        ImVec2 const bl[]{
            {minX + leg, maxY      },
            {minX,       maxY      },
            {minX,       maxY - leg}
        };
        drawList->AddPolyline(tl, 3, color, ImDrawFlags_None, stroke);
        drawList->AddPolyline(tr, 3, color, ImDrawFlags_None, stroke);
        drawList->AddPolyline(br, 3, color, ImDrawFlags_None, stroke);
        drawList->AddPolyline(bl, 3, color, ImDrawFlags_None, stroke);
        drawList->AddLine({centre.x - dashHalf, minY}, {centre.x + dashHalf, minY}, color, stroke);
        drawList->AddLine({centre.x - dashHalf, maxY}, {centre.x + dashHalf, maxY}, color, stroke);
        drawList->AddLine({minX, centre.y - dashHalf}, {minX, centre.y + dashHalf}, color, stroke);
        drawList->AddLine({maxX, centre.y - dashHalf}, {maxX, centre.y + dashHalf}, color, stroke);
        break;
    }
    case VectorIcon::PenTool: {
        // Upright fountain-pen nib with collar bar, shouldered outline, center slit, and breather hole.
        drawList->AddRectFilled(
            {centre.x - h * 0.52f, centre.y + h * 0.68f},
            {centre.x + h * 0.52f, centre.y + h * 0.98f},
            color,
            1.0f
        );
        ImVec2 const nibPoints[]{
            {centre.x,             centre.y - h * 0.98f},
            {centre.x + h * 0.66f, centre.y + h * 0.05f},
            {centre.x + h * 0.40f, centre.y + h * 0.62f},
            {centre.x - h * 0.40f, centre.y + h * 0.62f},
            {centre.x - h * 0.66f, centre.y + h * 0.05f},
        };
        drawList->AddPolyline(nibPoints, 5, color, ImDrawFlags_Closed, stroke);
        float const holeY = centre.y + h * 0.05f;
        float const holeR = std::max(1.4f, h * 0.20f);
        drawList->AddLine({centre.x, centre.y - h * 0.92f}, {centre.x, holeY}, color, stroke);
        drawList->AddCircleFilled({centre.x, holeY}, holeR, color);
        break;
    }
    case VectorIcon::SnapMagnet: {
        // Upright U-shaped horseshoe magnet with separated rectangular pole tips at the top of each leg.
        float const r          = h * 0.68f;
        float const topY       = centre.y - h * 0.85f;
        float const arcCenterY = centre.y + h * 0.15f;
        float const legStroke  = stroke * 1.45f;
        float const capBottomY = topY + h * 0.34f;
        float const gap        = std::max(1.2f, stroke * 0.85f);
        float const uStartY    = capBottomY + gap;
        float const capHalfW   = legStroke * 0.55f;
        drawList->AddRectFilled({centre.x - r - capHalfW, topY}, {centre.x - r + capHalfW, capBottomY}, color, 0.5f);
        drawList->AddRectFilled({centre.x + r - capHalfW, topY}, {centre.x + r + capHalfW, capBottomY}, color, 0.5f);
        drawList->PathLineTo({centre.x + r, uStartY});
        drawList->PathArcTo({centre.x, arcCenterY}, r, 0.0f, std::numbers::pi_v<float>, 16);
        drawList->PathLineTo({centre.x - r, uStartY});
        drawList->PathStroke(color, 0, legStroke);
        break;
    }
    case VectorIcon::MarkIn: {
        // Clean left bracket '[' centred on `centre` with balanced padding.
        float const thick   = std::max(stroke * 1.15f, h * 0.22f);
        float const cornerR = thick * 0.35f;
        float const leftX   = centre.x - h * 0.27f;
        float const rightX  = centre.x + h * 0.27f;
        float const topY    = centre.y - h * 0.72f;
        float const botY    = centre.y + h * 0.72f;
        drawList->AddRectFilled({leftX, topY}, {leftX + thick, botY}, color, cornerR);
        drawList->AddRectFilled({leftX, topY}, {rightX, topY + thick}, color, cornerR);
        drawList->AddRectFilled({leftX, botY - thick}, {rightX, botY}, color, cornerR);
        break;
    }
    case VectorIcon::MarkOut: {
        // Clean right bracket ']' mirroring MarkIn.
        float const thick   = std::max(stroke * 1.15f, h * 0.22f);
        float const cornerR = thick * 0.35f;
        float const leftX   = centre.x - h * 0.27f;
        float const rightX  = centre.x + h * 0.27f;
        float const topY    = centre.y - h * 0.72f;
        float const botY    = centre.y + h * 0.72f;
        drawList->AddRectFilled({rightX - thick, topY}, {rightX, botY}, color, cornerR);
        drawList->AddRectFilled({leftX, topY}, {rightX, topY + thick}, color, cornerR);
        drawList->AddRectFilled({leftX, botY - thick}, {rightX, botY}, color, cornerR);
        break;
    }
    }
}

bool vectorIconButton(char const* id, VectorIcon icon, char const* tooltip, bool active, bool enabled) {
    ButtonFrame const frame = squareButton(id, enabled, active);
    drawVectorIcon(
        ImGui::GetWindowDrawList(),
        {frame.origin.x + frame.size * 0.5f, frame.origin.y + frame.size * 0.5f},
        frame.size,
        frame.color,
        icon
    );
    itemTooltip(tooltip);
    return frame.clicked;
}

void drawIconCentred(ImDrawList* drawList, char const* icon, ImVec2 const& origin, float boxSize, ImU32 color) {
    float const iconSize = iconGlyphSize();
    // CalcTextSize reports the line box; the glyph's own X0/Y0/X1/Y1 are the ink bounds to centre on.
    ImFontGlyph const* glyph = nullptr;
    if (auto const codepoint = decodeUtf8(icon)) {
        if (ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(iconSize)) {
            glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint));
        }
    }

    ImVec2 position{origin.x, origin.y};
    if (glyph) {
        position.x += (boxSize - (glyph->X1 + glyph->X0)) * 0.5f;
        position.y += (boxSize - (glyph->Y1 + glyph->Y0)) * 0.5f;
        // Half-pixel positions blur the glyph and read as misalignment next to snapped text.
        position.y = std::floor(position.y + 0.5f);
    } else {
        ImVec2 const fallback  = ImGui::CalcTextSize(icon);
        position.x            += (boxSize - fallback.x) * 0.5f;
        position.y            += (boxSize - fallback.y) * 0.5f;
    }
    drawList->AddText(ImGui::GetFont(), iconSize, position, color, icon);
}

void drawIconAtCentre(ImDrawList* drawList, char const* icon, ImVec2 const& centre, ImU32 color) {
    float const        iconSize = iconGlyphSize();
    ImFontGlyph const* glyph    = nullptr;
    if (auto const codepoint = decodeUtf8(icon)) {
        if (ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(iconSize)) {
            glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint));
        }
    }
    if (!glyph) {
        ImVec2 const fallback = ImGui::CalcTextSize(icon);
        drawIconCentred(drawList, icon, {centre.x - fallback.x * 0.5f, centre.y - fallback.y * 0.5f}, 0.0f, color);
        return;
    }
    ImVec2 const position{
        std::floor(centre.x - (glyph->X0 + glyph->X1) * 0.5f + 0.5f),
        std::floor(centre.y - (glyph->Y0 + glyph->Y1) * 0.5f + 0.5f)
    };
    drawList->AddText(ImGui::GetFont(), iconSize, position, color, icon);
}

bool iconButton(char const* id, char const* icon, char const* tooltip, bool enabled) {
    return iconButtonImpl(id, icon, tooltip, enabled, false);
}

bool iconToggle(char const* id, char const* icon, char const* tooltip, bool active, bool enabled) {
    return iconButtonImpl(id, icon, tooltip, enabled, active);
}

float dropdownChipWidth(char const* label, char const* icon) {
    float const padX    = 8.0f * metrics::scale();
    float const iconBox = icon ? metrics::iconGlyph() + padX * 0.5f : 0.0f;
    return padX + iconBox + ImGui::CalcTextSize(label).x + padX * 0.5f + metrics::iconButton() * 0.5f + padX * 0.5f;
}

bool dropdownChip(char const* id, char const* label, char const* tooltip, bool enabled, char const* icon) {
    float const  height    = metrics::iconButton();
    float const  padX      = 8.0f * metrics::scale();
    float const  iconBox   = icon ? metrics::iconGlyph() : 0.0f;
    float const  caretW    = height * 0.5f;
    float const  textWidth = ImGui::CalcTextSize(label).x;
    float const  width     = dropdownChipWidth(label, icon);
    ImVec2 const origin    = ImGui::GetCursorScreenPos();

    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {width, height});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    auto*       drawList = ImGui::GetWindowDrawList();
    ImU32 const fill     = held ? theme::kInputBgActive : hovered ? theme::kInputBgHover : theme::kInputBg;
    ImU32 const border   = (enabled && (hovered || held)) ? theme::kButtonBorder : theme::kFineDivider;
    float const rounding = theme::kButtonRounding * metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, fill, rounding);
    drawList->AddRect(origin, {origin.x + width, origin.y + height}, border, rounding, 0, 1.0f);
    ImU32 const textColor = enabled ? theme::kText : theme::kTextDim;
    ImU32 const iconColor = enabled ? (hovered ? theme::kIconHighlight : theme::kIconInactive) : theme::kTextDim;

    // Icon aligns to the text's optical middle, not the chip's, so chips match timeline rows.
    ImVec2 const textPos{
        origin.x + padX + (icon ? iconBox + padX * 0.5f : 0.0f),
        textYForCentre(origin.y + height * 0.5f, label)
    };
    float x = origin.x + padX;
    if (icon) {
        drawIconAtCentre(drawList, icon, {x + iconBox * 0.5f, textInkCentre(textPos.y, label)}, iconColor);
        x += iconBox + padX * 0.5f;
    }
    drawList->AddText(textPos, textColor, label);
    x += textWidth + padX * 0.5f;

    // The caret is a stroked chevron so it matches the other vector marks instead of a text glyph.
    float const  stroke = std::max(1.5f, height * 0.045f);
    ImVec2 const c{x + caretW * 0.5f, origin.y + height * 0.5f};
    float const  w = height * 0.11f;
    drawList->AddLine({c.x - w, c.y - w * 0.5f}, {c.x, c.y + w * 0.5f}, iconColor, stroke);
    drawList->AddLine({c.x, c.y + w * 0.5f}, {c.x + w, c.y - w * 0.5f}, iconColor, stroke);

    itemTooltip(tooltip);
    return clicked;
}

namespace {

struct PopupAnchor {
    ImVec2 min;
    ImVec2 max;
    ImVec2 size; // Last measured popup size, so a menu that would run off screen can flip above its trigger.
};

std::unordered_map<ImGuiID, PopupAnchor>& popupAnchors() {
    static std::unordered_map<ImGuiID, PopupAnchor> anchors;
    return anchors;
}

// Whole pixels: a constrained popup size is truncated, so fractional padding would leave the popup a fraction shorter
// than its content and bring up a scrollbar.
[[nodiscard]] ImVec2 menuWindowPadding() {
    return {std::round(10.0f * metrics::scale()), std::round(6.0f * metrics::scale())};
}

void pushMenuItemSpacing() {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0f * metrics::scale(), 6.0f * metrics::scale()});
}

} // namespace

void openAnchoredPopup(char const* popupId) {
    openAnchoredPopup(popupId, ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

void openAnchoredPopup(char const* popupId, ImVec2 anchorMin, ImVec2 anchorMax) {
    popupAnchors()[ImGui::GetID(popupId)] = PopupAnchor{anchorMin, anchorMax, {}};
    ImGui::OpenPopup(popupId);
}

float anchoredPopupTriggerWidth(char const* popupId) {
    auto const anchor = popupAnchors().find(ImGui::GetID(popupId));
    if (anchor == popupAnchors().end()) return 0.0f;
    return std::max(0.0f, anchor->second.max.x - anchor->second.min.x);
}

bool beginAnchoredPopup(char const* popupId, float minWidth) {
    ImGuiID const id     = ImGui::GetID(popupId);
    auto&         store  = popupAnchors();
    auto const    anchor = store.find(id);
    if (anchor != store.end() && ImGui::IsPopupOpen(popupId)) {
        auto const*  viewport = ImGui::GetMainViewport();
        float const  gap      = 2.0f * metrics::scale();
        float const  width    = std::min(
            std::max(anchor->second.max.x - anchor->second.min.x, minWidth),
            std::max(1.0f, viewport->WorkSize.x)
        );
        ImVec2 const size    = anchor->second.size;
        ImVec2 const workMin = viewport->WorkPos;
        ImVec2 const workMax{viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y};
        ImVec2       pos{anchor->second.min.x, anchor->second.max.y + gap};
        // Menus near the bottom edge (the timeline transport) open upwards rather than off screen; one that fits on
        // neither side slides up just far enough to stay on screen.
        if (size.y > 0.0f && pos.y + size.y > workMax.y) {
            float const above = anchor->second.min.y - gap - size.y;
            pos.y             = above >= workMin.y ? above : std::max(workMin.y, workMax.y - size.y);
        }
        // The known minimum width keeps the first frame on screen before the real size is measured.
        float const right = std::max(size.x, width);
        if (pos.x + right > workMax.x) pos.x = std::max(workMin.x, workMax.x - right);
        ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
        // Never larger than the viewport: a menu with more items than fit scrolls instead of running off screen.
        ImGui::SetNextWindowSizeConstraints(
            {width, 0.0f},
            {std::max(width, viewport->WorkSize.x), std::max(1.0f, viewport->WorkSize.y)}
        );
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, menuWindowPadding());
    bool const open = ImGui::BeginPopup(popupId);
    ImGui::PopStyleVar();
    if (!open) {
        if (anchor != store.end() && !ImGui::IsPopupOpen(popupId)) store.erase(anchor);
        return false;
    }
    if (anchor != store.end()) anchor->second.size = ImGui::GetWindowSize();
    pushMenuItemSpacing();
    return true;
}

void endAnchoredPopup() {
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

void consumeEscape() {
    ImGui::SetKeyOwner(ImGuiKey_Escape, ImGui::GetID("##escape-handled"), ImGuiInputFlags_LockUntilRelease);
}

void closeTopPopupOnEscape() {
    ImGuiContext const& g    = *ImGui::GetCurrentContext();
    int const           open = g.OpenPopupStack.Size;
    ImGuiWindow const*  top  = open > 0 ? g.OpenPopupStack.back().Window : nullptr;
    EscapeState const   state{
        ImGui::IsKeyPressed(ImGuiKey_Escape, false),
        ImGui::GetIO().WantTextInput,
        open,
        top != nullptr,
        top != nullptr && (top->Flags & ImGuiWindowFlags_Modal) != 0
    };
    if (!escapeClosesTopPopup(state)) return;
    ImGui::ClosePopupToLevel(open - 1, true);
    consumeEscape();
}

bool beginMenu(char const* label, bool enabled) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, menuWindowPadding());
    bool const open = ImGui::BeginMenu(label, enabled);
    ImGui::PopStyleVar();
    if (open) pushMenuItemSpacing();
    return open;
}

void endMenu() {
    ImGui::PopStyleVar();
    ImGui::EndMenu();
}

bool beginCombo(char const* id, char const* preview) {
    // Combo popups take their horizontal padding from FramePadding.x to line up with the preview text.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, menuWindowPadding());
    ImGui::PushStyleVarX(ImGuiStyleVar_FramePadding, menuWindowPadding().x);
    bool const open = ImGui::BeginCombo(id, preview);
    ImGui::PopStyleVar(2);
    if (open) pushMenuItemSpacing();
    return open;
}

void endCombo() {
    ImGui::PopStyleVar();
    ImGui::EndCombo();
}

void noActiveProjectPlaceholder() {
    ImGui::TextDisabled("%s", "playback.refactorEditor.common.noActiveProject"_tr().c_str());
}

} // namespace playback::editor::ui::widgets
