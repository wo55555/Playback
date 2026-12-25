#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/components/PopupEscape.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/iconfont.h"

#include "playback/core/i18n/I18n.h"
#include "playback/ui/component/Overlay.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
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
    float const  size  = ImGui::GetFontSize();
    ImFontBaked* baked = ImGui::GetFont()->GetFontBaked(size);
    float const  scale = (baked && baked->Size > 0.0f) ? (size / baked->Size) : 1.0f;
    if (!baked) return std::nullopt;
    std::optional<InkBounds> bounds;
    for (char const* cursor = text; *cursor != '\0';) {
        int        length     = 1;
        auto const codepoint  = decodeUtf8(cursor, length);
        cursor               += length;
        if (!codepoint || *codepoint == ' ') continue;
        ImFontGlyph const* glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint));
        if (!glyph || !glyph->Visible) continue;
        float const y0 = glyph->Y0 * scale;
        float const y1 = glyph->Y1 * scale;
        if (!bounds) bounds = InkBounds{y0, y1};
        else {
            bounds->y0 = std::min(bounds->y0, y0);
            bounds->y1 = std::max(bounds->y1, y1);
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
    if (!metrics::activeUiMetrics().enableHoverTooltips) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    hoverTooltip(text);
}

static ImVec2 tooltipPad() { return {8.0f * metrics::scale(), 5.0f * metrics::scale()}; }

static void drawTooltipBox(char const* text, ImVec2 origin, ImVec2 size, float wrapWidth);

void hoverTooltip(char const* text) { playback::ui::tooltip(text); }

void hoverTooltipBelow(char const* text, float startX, float top, float left, float right) {
    if (!text || !metrics::activeUiMetrics().enableHoverTooltips) return;

    ImVec2 const pad       = tooltipPad();
    float const  wrapWidth = std::max(1.0f, std::min(metrics::font() * 26.0f, right - left - pad.x * 2.0f));
    ImVec2 const textSize  = ImGui::CalcTextSize(text, nullptr, false, wrapWidth);
    float const  width     = textSize.x + pad.x * 2.0f;
    float const  x         = std::max(left, std::min(startX, right - width));
    drawTooltipBox(text, {x, top}, {width, textSize.y + pad.y * 2.0f}, wrapWidth);
}

static void drawTooltipBox(char const* text, ImVec2 origin, ImVec2 size, float wrapWidth) {
    float const  scale    = metrics::scale();
    ImVec2 const pad      = tooltipPad();
    float const  rounding = theme::kButtonRounding * scale;
    // Lifted above the obsidian panels with a soft shadow and crisp hairline border.
    auto*        drawList = ImGui::GetForegroundDrawList();
    ImVec2 const max{origin.x + size.x, origin.y + size.y};
    float const  shadow = 3.0f * scale;
    drawList->AddRectFilled(
        {origin.x + shadow * 0.5f, origin.y + shadow},
        {max.x + shadow * 0.5f, max.y + shadow},
        theme::kTooltipShadow,
        rounding
    );
    drawList->AddRectFilled(origin, max, theme::kTooltipBg, rounding);
    drawList->AddRect(origin, max, theme::kTooltipBorder, rounding, 0, 1.0f);
    drawList->AddText(nullptr, 0.0f, {origin.x + pad.x, origin.y + pad.y}, theme::kText, text, nullptr, wrapWidth);
}

namespace {

struct ButtonFrame {
    ImVec2 origin;
    float  size;
    bool   clicked;
    ImU32  color;
};

// Quiet borderless square chrome: transparent at rest, tonal pill on hover, soft accent pill when active.
ButtonFrame squareButton(char const* id, bool enabled, bool active) {
    ButtonFrame frame{};
    frame.size   = iconButtonSize();
    frame.origin = ImGui::GetCursorScreenPos();

    auto const res = playback::ui::interact(
        id,
        core::ui::RectF{frame.origin.x, frame.origin.y, frame.size, frame.size},
        playback::ui::InteractionOptions{.enabled = enabled, .advanceCursor = true}
    );
    frame.clicked = res.clicked;

    ImU32 fill   = IM_COL32(0x00, 0x00, 0x00, 0x00);
    ImU32 border = IM_COL32(0x00, 0x00, 0x00, 0x00);
    if (active) {
        if (!enabled) {
            fill   = theme::withAlpha(theme::kAccent, 0x1c);
            border = theme::withAlpha(theme::kAccent, 0x38);
        } else if (res.held) {
            fill   = theme::withAlpha(theme::kAccent, 0x57);
            border = theme::withAlpha(theme::kAccentHover, 0xad);
        } else if (res.hovered) {
            fill   = theme::withAlpha(theme::kAccent, 0x42);
            border = theme::withAlpha(theme::kAccent, 0x94);
        } else {
            fill   = theme::withAlpha(theme::kAccent, 0x2e);
            border = theme::withAlpha(theme::kAccent, 0x73);
        }
    }

    float const  rounding = theme::kButtonRounding * metrics::scale();
    ImVec2 const maxPos{frame.origin.x + frame.size, frame.origin.y + frame.size};
    auto*        drawList = ImGui::GetWindowDrawList();
    if ((fill & IM_COL32_A_MASK) != 0) {
        drawList->AddRectFilled(frame.origin, maxPos, fill, rounding);
    }
    if (!active && enabled) {
        playback::ui::paintStateOverlay(drawList, res.visualRect, res.state, core::ui::Palette::kTextPrimary, rounding);
    }
    if ((border & IM_COL32_A_MASK) != 0) {
        drawList->AddRect(frame.origin, maxPos, border, rounding, 0, 1.0f);
    }

    constexpr ImU32 kActiveIconTint = IM_COL32(0x7d, 0xb5, 0xff, 0xff);
    if (!enabled) {
        frame.color = theme::kTextDim;
    } else if (active) {
        frame.color = (res.hovered || res.held) ? theme::kText : kActiveIconTint;
    } else {
        frame.color = (res.hovered || res.held) ? theme::kText : theme::kIconInactive;
    }
    return frame;
}

// ImGui::Button centres by advance width, which drifts for monospaced icon glyphs.
bool iconButtonImpl(char const* id, char const* icon, char const* tooltip, bool enabled, bool active) {
    ButtonFrame const frame = squareButton(id, enabled, active);
    drawIconCentred(ImGui::GetWindowDrawList(), icon, frame.origin, frame.size, frame.color);
    itemTooltip(tooltip);
    return frame.clicked;
}

// Rounded convex triangle for transport icons so corners read sleek rather than razor-sharp.
void addRoundedTriangle(
    ImDrawList*   drawList,
    ImVec2 const& c,
    float         left,
    float         right,
    float         h,
    bool          pointsRight,
    ImU32         color
) {
    std::array<ImVec2, 3> const v = pointsRight
        ? std::array<ImVec2, 3>{{{c.x + left, c.y - h}, {c.x + right, c.y}, {c.x + left, c.y + h}}}
        : std::array<ImVec2, 3>{{{c.x + right, c.y - h}, {c.x + right, c.y + h}, {c.x + left, c.y}}};

    float const targetCut = std::max(0.75f, h * 0.22f);
    ImVec2      poly[9]{};
    for (int i = 0; i < 3; ++i) {
        ImVec2 const& curr = v[static_cast<std::size_t>(i)];
        ImVec2 const& prev = v[static_cast<std::size_t>((i + 2) % 3)];
        ImVec2 const& next = v[static_cast<std::size_t>((i + 1) % 3)];
        ImVec2 const  dPrev{prev.x - curr.x, prev.y - curr.y};
        ImVec2 const  dNext{next.x - curr.x, next.y - curr.y};
        float const   lenPrev = std::hypot(dPrev.x, dPrev.y);
        float const   lenNext = std::hypot(dNext.x, dNext.y);
        if (lenPrev <= 1e-4f || lenNext <= 1e-4f) {
            poly[i * 3 + 0] = curr;
            poly[i * 3 + 1] = curr;
            poly[i * 3 + 2] = curr;
            continue;
        }
        float const  cut = std::min(targetCut, 0.35f * std::min(lenPrev, lenNext));
        ImVec2 const qIn{curr.x + dPrev.x * (cut / lenPrev), curr.y + dPrev.y * (cut / lenPrev)};
        ImVec2 const qOut{curr.x + dNext.x * (cut / lenNext), curr.y + dNext.y * (cut / lenNext)};
        ImVec2 const mid{
            0.25f * qIn.x + 0.5f * curr.x + 0.25f * qOut.x,
            0.25f * qIn.y + 0.5f * curr.y + 0.25f * qOut.y
        };
        poly[i * 3 + 0] = qIn;
        poly[i * 3 + 1] = mid;
        poly[i * 3 + 2] = qOut;
    }
    drawList->AddConvexPolyFilled(poly, 9, color);
}

void addBar(ImDrawList* drawList, ImVec2 const& c, float left, float right, float h, ImU32 color) {
    float const rounding = (right - left) * 0.42f;
    drawList->AddRectFilled({c.x + left, c.y - h}, {c.x + right, c.y + h}, color, rounding);
}

} // namespace

ImU32 drawRailButtonChrome(
    ImDrawList*   drawList,
    ImVec2 const& minPos,
    float         size,
    bool          active,
    bool          hovered,
    bool          held,
    bool          enabled
) {
    float const  scale    = metrics::scale();
    float const  rounding = std::min(theme::kButtonRounding * scale, size * 0.28f);
    ImVec2 const maxPos{minPos.x + size, minPos.y + size};
    if (active) {
        ImU32 const fill   = !enabled ? theme::withAlpha(theme::kAccent, 0x1c)
                                      : theme::withAlpha(theme::kAccent, held ? 0x52 : (hovered ? 0x42 : 0x32));
        ImU32 const border = !enabled ? theme::withAlpha(theme::kAccent, 0x38)
                                      : theme::withAlpha(theme::kAccentHover, held ? 0xb8 : (hovered ? 0x9e : 0x80));
        drawList->AddRectFilled(minPos, maxPos, fill, rounding);
        drawList->AddRect(minPos, maxPos, border, rounding, 0, 1.0f);
    } else if (enabled && (hovered || held)) {
        drawList->AddRectFilled(minPos, maxPos, IM_COL32(0xff, 0xff, 0xff, held ? 0x1e : 0x12), rounding);
    }
    if (!enabled) return theme::kTextDim;
    if (active) return theme::kIconHighlight;
    return (hovered || held) ? theme::kIconActive : theme::kIconInactive;
}

float textOffsetInBox(float boxHeight) {
    float const  fontSize = ImGui::GetFontSize();
    ImFontBaked* baked    = ImGui::GetFont()->GetFontBaked(fontSize);
    float const  scale    = (baked && baked->Size > 0.0f) ? (fontSize / baked->Size) : 1.0f;
    if (baked) {
        if (ImFontGlyph const* cap = baked->FindGlyphNoFallback('H')) {
            return std::floor((boxHeight - (cap->Y0 + cap->Y1) * scale) * 0.5f + 0.5f);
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
    // Transport icons sit in a ~0.46-0.50 optical box so triangles and bars stay sleek and light.
    float const th     = boxSize * 0.235f;
    float const h      = boxSize * 0.285f;
    float const stroke = std::max(1.5f, boxSize * 0.045f);
    switch (icon) {
    case VectorIcon::Play:
        addRoundedTriangle(drawList, centre, -th * 0.62f, th * 0.98f, th, true, color);
        break;
    case VectorIcon::Pause: {
        float const barH = th * 0.94f;
        float const barW = th * 0.36f;
        float const gap  = th * 0.42f;
        addBar(drawList, centre, -gap * 0.5f - barW, -gap * 0.5f, barH, color);
        addBar(drawList, centre, gap * 0.5f, gap * 0.5f + barW, barH, color);
        break;
    }
    case VectorIcon::StepBack:
        addRoundedTriangle(drawList, centre, -th * 1.02f, -th * 0.08f, th * 0.80f, false, color);
        addRoundedTriangle(drawList, centre, th * 0.08f, th * 1.02f, th * 0.80f, false, color);
        break;
    case VectorIcon::StepForward:
        addRoundedTriangle(drawList, centre, -th * 1.02f, -th * 0.08f, th * 0.80f, true, color);
        addRoundedTriangle(drawList, centre, th * 0.08f, th * 1.02f, th * 0.80f, true, color);
        break;
    case VectorIcon::SkipStart: {
        float const barW   = std::max(1.5f, th * 0.28f);
        float const gap    = th * 0.22f;
        float const triW   = th * 1.24f;
        float const startX = -(barW + gap + triW) * 0.5f;
        addBar(drawList, centre, startX, startX + barW, th * 0.90f, color);
        addRoundedTriangle(drawList, centre, startX + barW + gap, startX + barW + gap + triW, th * 0.88f, false, color);
        break;
    }
    case VectorIcon::SkipEnd: {
        float const barW   = std::max(1.5f, th * 0.28f);
        float const gap    = th * 0.22f;
        float const triW   = th * 1.24f;
        float const startX = -(barW + gap + triW) * 0.5f;
        addRoundedTriangle(drawList, centre, startX, startX + triW, th * 0.88f, true, color);
        addBar(drawList, centre, startX + triW + gap, startX + triW + gap + barW, th * 0.90f, color);
        break;
    }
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
    case VectorIcon::Pin:
    case VectorIcon::PinFilled: {
        // 45-degree diagonal pushpin tilted bottom-left: flat cap, narrow neck, wide shoulder flange, fine needle.
        constexpr float kInvSqrt2 = 0.70710678f;
        auto const      pt        = [&](float along, float perp) -> ImVec2 {
            return {
                centre.x + (kInvSqrt2 * along - kInvSqrt2 * perp) * h,
                centre.y + (-kInvSqrt2 * along - kInvSqrt2 * perp) * h,
            };
        };
        ImVec2 const capTopL    = pt(0.88f, 0.36f);
        ImVec2 const capTopR    = pt(0.88f, -0.36f);
        ImVec2 const capBotR    = pt(0.64f, -0.36f);
        ImVec2 const capBotL    = pt(0.64f, 0.36f);
        ImVec2 const neckTopL   = pt(0.64f, 0.20f);
        ImVec2 const neckTopR   = pt(0.64f, -0.20f);
        ImVec2 const neckBotR   = pt(0.18f, -0.20f);
        ImVec2 const neckBotL   = pt(0.18f, 0.20f);
        ImVec2 const flangeTopL = pt(-0.04f, 0.62f);
        ImVec2 const flangeTopR = pt(-0.04f, -0.62f);
        ImVec2 const flangeBotR = pt(-0.22f, -0.62f);
        ImVec2 const flangeBotL = pt(-0.22f, 0.62f);
        ImVec2 const needleBase = pt(-0.22f, 0.0f);
        ImVec2 const needleTip  = pt(-0.96f, 0.0f);

        if (icon == VectorIcon::PinFilled) {
            drawList->AddQuadFilled(capTopL, capTopR, capBotR, capBotL, color);
            drawList->AddQuadFilled(neckTopL, neckTopR, neckBotR, neckBotL, color);
            drawList->AddQuadFilled(neckBotL, neckBotR, flangeTopR, flangeTopL, color);
            drawList->AddQuadFilled(flangeTopL, flangeTopR, flangeBotR, flangeBotL, color);
            drawList->AddLine(needleBase, needleTip, color, std::max(1.5f, stroke * 1.15f));
        } else {
            ImVec2 const outline[]{
                capTopL,
                capTopR,
                capBotR,
                neckTopR,
                neckBotR,
                flangeTopR,
                flangeBotR,
                flangeBotL,
                flangeTopL,
                neckBotL,
                neckTopL,
                capBotL,
            };
            drawList->AddPolyline(outline, 12, color, ImDrawFlags_Closed, stroke);
            drawList->AddLine(needleBase, needleTip, color, stroke);
        }
        break;
    }
    case VectorIcon::MultiTrack: {
        // Three horizontal mini-track lanes with staggered rounded clip blocks.
        float const leftX       = centre.x - h * 0.88f;
        float const rightX      = centre.x + h * 0.88f;
        float const spanW       = rightX - leftX;
        float const blockHalfH  = std::max(1.6f, h * 0.21f);
        float const blockR      = blockHalfH * 0.65f;
        float const railStroke  = std::max(1.0f, stroke * 0.65f);
        ImVec4      railCol     = ImGui::ColorConvertU32ToFloat4(color);
        railCol.w              *= 0.35f;
        ImU32 const railColor   = ImGui::ColorConvertFloat4ToU32(railCol);

        float const rowYs[3]{centre.y - h * 0.60f, centre.y, centre.y + h * 0.60f};
        for (float const ry : rowYs) {
            drawList->AddLine({leftX, ry}, {rightX, ry}, railColor, railStroke);
        }
        auto const addClip = [&](int row, float t0, float t1) {
            float const ry = rowYs[row];
            drawList->AddRectFilled(
                {leftX + spanW * t0, ry - blockHalfH},
                {leftX + spanW * t1, ry + blockHalfH},
                color,
                blockR
            );
        };
        addClip(0, 0.00f, 0.56f);
        addClip(0, 0.70f, 0.96f);
        addClip(1, 0.18f, 0.84f);
        addClip(2, 0.04f, 0.38f);
        addClip(2, 0.50f, 1.00f);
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
    ImFontBaked*       baked     = ImGui::GetFont()->GetFontBaked(iconSize);
    float const        scale     = (baked && baked->Size > 0.0f) ? (iconSize / baked->Size) : 1.0f;
    auto const         codepoint = decodeUtf8(icon);
    ImFontGlyph const* glyph =
        baked && codepoint ? baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint)) : nullptr;

    ImVec2 position{origin.x, origin.y};
    if (glyph) {
        position.x += (boxSize - (glyph->X0 + glyph->X1) * scale) * 0.5f;
        position.y += (boxSize - (glyph->Y0 + glyph->Y1) * scale) * 0.5f;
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
    float const        iconSize  = iconGlyphSize();
    ImFontBaked*       baked     = ImGui::GetFont()->GetFontBaked(iconSize);
    float const        scale     = (baked && baked->Size > 0.0f) ? (iconSize / baked->Size) : 1.0f;
    auto const         codepoint = decodeUtf8(icon);
    ImFontGlyph const* glyph =
        baked && codepoint ? baked->FindGlyphNoFallback(static_cast<ImWchar>(*codepoint)) : nullptr;
    if (!glyph) {
        ImVec2 const fallback = ImGui::CalcTextSize(icon);
        drawIconCentred(drawList, icon, {centre.x - fallback.x * 0.5f, centre.y - fallback.y * 0.5f}, 0.0f, color);
        return;
    }
    ImVec2 const position{
        std::floor(centre.x - (glyph->X0 + glyph->X1) * scale * 0.5f + 0.5f),
        std::floor(centre.y - (glyph->Y0 + glyph->Y1) * scale * 0.5f + 0.5f)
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
    ImU32 const fill     = !enabled ? IM_COL32(0xff, 0xff, 0xff, 0x05)
                         : held     ? IM_COL32(0xff, 0xff, 0xff, 0x21)
                         : hovered  ? IM_COL32(0xff, 0xff, 0xff, 0x17)
                                    : IM_COL32(0xff, 0xff, 0xff, 0x0a);
    ImU32 const border =
        (enabled && (hovered || held)) ? IM_COL32(0xff, 0xff, 0xff, 0x29) : IM_COL32(0xff, 0xff, 0xff, 0x12);
    float const rounding = theme::kButtonRounding * metrics::scale();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, fill, rounding);
    drawList->AddRect(origin, {origin.x + width, origin.y + height}, border, rounding, 0, 1.0f);
    ImU32 const textColor = enabled ? theme::kText : theme::kTextDim;
    ImU32 const iconColor =
        enabled ? ((hovered || held) ? theme::kText : theme::withAlpha(theme::kText, 0xd9)) : theme::kTextDim;
    ImU32 const caretColor = enabled ? ((hovered || held) ? theme::kText : theme::kTextSecondary) : theme::kTextDim;

    // Icon aligns to the text's optical middle, not the chip's, so chips match timeline rows.
    ImVec2 const textPos{
        origin.x + padX + (icon ? iconBox + padX * 0.5f : 0.0f),
        textYForCentre(origin.y + height * 0.5f, label)
    };
    float x = origin.x + padX;
    if (icon) {
        drawIconAtCentre(drawList, icon, {x + iconBox * 0.5f, origin.y + height * 0.5f}, iconColor);
        x += iconBox + padX * 0.5f;
    }
    drawList->AddText(textPos, textColor, label);
    x += textWidth + padX * 0.5f;

    // Compact stroked polyline chevron avoids an overlapping AA seam at the apex.
    float const  stroke = std::max(1.35f, height * 0.045f);
    ImVec2 const c{x + caretW * 0.5f, origin.y + height * 0.5f};
    float const  w = height * 0.10f;
    ImVec2 const chevron[3]{
        {c.x - w, c.y - w * 0.45f},
        {c.x,     c.y + w * 0.45f},
        {c.x + w, c.y - w * 0.45f}
    };
    drawList->AddPolyline(chevron, 3, caretColor, ImDrawFlags_None, stroke);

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

constexpr ImU32 kPopupSurfaceBg  = IM_COL32(0x18, 0x1c, 0x24, 0xfc);
constexpr ImU32 kPopupSurfaceRim = IM_COL32(0xff, 0xff, 0xff, 0x1c); // ~11% hairline rim

// Whole pixels: a constrained popup size is truncated, so fractional padding would leave the popup a fraction shorter
// than its content and bring up a scrollbar.
[[nodiscard]] ImVec2 menuWindowPadding() {
    float const pad = std::round(8.0f * metrics::scale());
    return {pad, pad};
}

void pushPopupWindowStyle() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, menuWindowPadding());
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * metrics::scale());
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kPopupSurfaceBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kPopupSurfaceRim);
}

void popPopupWindowStyle() {
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void pushMenuBodyStyle() {
    // Keep ImGuiCol_Border at the bottom of the color stack so EndPopup/EndMenu/EndCombo renders the popup rim with it.
    ImGui::PushStyleColor(ImGuiCol_Border, kPopupSurfaceRim);
    ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(0xff, 0xff, 0xff, 0x0e));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(0xff, 0xff, 0xff, 0x16));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, theme::withAlpha(theme::kAccent, 0x38));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.0f * metrics::scale(), 5.0f * metrics::scale()});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kFrameRounding * metrics::scale());
}

void popMenuBodyStyleBeforeEnd() {
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
}

void popMenuBodyBorderAfterEnd() { ImGui::PopStyleColor(1); }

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
        float const  gap      = 4.0f * metrics::scale();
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
    pushPopupWindowStyle();
    bool const open = ImGui::BeginPopup(popupId);
    popPopupWindowStyle();
    if (!open) {
        if (anchor != store.end() && !ImGui::IsPopupOpen(popupId)) store.erase(anchor);
        return false;
    }
    if (anchor != store.end()) anchor->second.size = ImGui::GetWindowSize();
    pushMenuBodyStyle();
    return true;
}

void endAnchoredPopup() {
    popMenuBodyStyleBeforeEnd();
    ImGui::EndPopup();
    popMenuBodyBorderAfterEnd();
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
    pushPopupWindowStyle();
    bool const open = ImGui::BeginMenu(label, enabled);
    popPopupWindowStyle();
    if (open) pushMenuBodyStyle();
    return open;
}

void endMenu() {
    popMenuBodyStyleBeforeEnd();
    ImGui::EndMenu();
    popMenuBodyBorderAfterEnd();
}

bool beginCombo(char const* id, char const* preview) {
    // Combo popups take their horizontal padding from FramePadding.x to line up with the preview text.
    pushPopupWindowStyle();
    ImGui::PushStyleVarX(ImGuiStyleVar_FramePadding, menuWindowPadding().x);
    bool const open = ImGui::BeginCombo(id, preview);
    ImGui::PopStyleVar(1);
    popPopupWindowStyle();
    if (open) pushMenuBodyStyle();
    return open;
}

void endCombo() {
    popMenuBodyStyleBeforeEnd();
    ImGui::EndCombo();
    popMenuBodyBorderAfterEnd();
}

void noActiveProjectPlaceholder() {
    ImGui::TextDisabled("%s", "playback.refactorEditor.common.noActiveProject"_tr().c_str());
}

} // namespace playback::editor::ui::widgets
