#include "SelectReplayScreen.h"

#include "playback/configuration/PreferencesStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/utils/PathUtf8.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/game/System.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/ui/HostUi.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/component/SearchBar.h"
#include "playback/ui/component/Selection.h"
#include "playback/ui/foundation/Context.h"
#include "playback/utils/PathUtils.h"
#include "playback/utils/ShellUtils.h"
#include "playback/utils/TimeUtils.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>

namespace playback::screen::select_replay {

using namespace playback::i18n::literals;
namespace browser = playback::state::browser;
namespace theme   = playback::editor::ui::theme;

namespace {

// Restrained relative font scales layered cleanly on top of style.FontScaleMain (no double scaling).
constexpr float kFontScaleTableHeader = 0.85f;
constexpr float kFontScaleBadge       = 0.86f;
constexpr float kFontScaleMeta        = 0.88f;
constexpr float kFontScaleBody        = 1.00f;
constexpr float kFontScaleCardTitle   = 1.04f;
constexpr float kFontScaleDetailTitle = 1.14f;
constexpr float kFontScaleNavTitle    = 1.16f;
constexpr float kFontScaleEmptyIcon   = 1.75f;

// Obsidian Craft surface and hairline tones aligned with EditorTheme tokens.
constexpr ImU32 kSurfaceCard          = IM_COL32(0x17, 0x1b, 0x22, 0xff);
constexpr ImU32 kSurfaceCardHover     = IM_COL32(0x1d, 0x23, 0x2e, 0xff);
constexpr ImU32 kSurfaceCardSelected  = IM_COL32(0x1b, 0x24, 0x33, 0xff);
constexpr ImU32 kSurfaceCardRimHover  = IM_COL32(0xff, 0xff, 0xff, 0x21); // ~13% hairline
constexpr ImU32 kSurfaceSegmentActive = IM_COL32(0x24, 0x2b, 0x37, 0xff);
constexpr ImU32 kSurfaceOverlaySheet  = IM_COL32(0x15, 0x19, 0x21, 0xf5); // #151921 @ 96%
constexpr ImU32 kSurfaceModalSheet    = IM_COL32(0x18, 0x1c, 0x24, 0xf6); // #181c24 @ 96%
constexpr ImU32 kSurfaceScrim         = IM_COL32(0x06, 0x08, 0x0c, 0x99);
constexpr ImU32 kSurfaceModalScrim    = IM_COL32(0x05, 0x07, 0x0b, 0xb2); // #05070b @ 70%
constexpr ImU32 kRowHairline          = IM_COL32(0xff, 0xff, 0xff, 0x0c); // ~4.7% hairline
constexpr ImU32 kRowHoverFill         = IM_COL32(0xff, 0xff, 0xff, 0x0b); // ~4.5% wash
constexpr ImU32 kRowSelectedFill      = IM_COL32(0x3b, 0x82, 0xf6, 0x1f); // ~12% accent wash
constexpr ImU32 kGlassStatusBg        = IM_COL32(0x0d, 0x0f, 0x13, 0xc0); // rgba(13,15,19,192)
constexpr ImU32 kGlassStatusBorder    = IM_COL32(0xff, 0xff, 0xff, 0x1a); // ~10% whisper rim
constexpr ImU32 kGlassDurationBg      = IM_COL32(0x0d, 0x0f, 0x13, 0xc8); // rgba(13,15,19,200)
constexpr ImU32 kGlassDurationBorder  = IM_COL32(0xff, 0xff, 0xff, 0x14);
constexpr ImU32 kGlassDurationText    = IM_COL32(0xf2, 0xf4, 0xf8, 0xff);
constexpr ImU32 kDotPlayable          = IM_COL32(0x34, 0xd3, 0x99, 0xff);
constexpr ImU32 kDotCrossVersion      = IM_COL32(0xf5, 0x9e, 0x0b, 0xff);
constexpr ImU32 kDotBroken            = IM_COL32(0xef, 0x44, 0x44, 0xff);

[[nodiscard]] std::string_view trimView(std::string_view text) noexcept {
    auto isSpace = [](char ch) noexcept { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
    return text;
}

[[nodiscard]] bool hasDistinctWorldName(playback::state::ReplayBrowserEntry const& replay) {
    std::string_view const world = trimView(replay.worldName);
    if (world.empty()) return false;
    std::string const      display = replay.displayName();
    std::string_view const title   = trimView(display);
    return world != title;
}

[[nodiscard]] int resolvedGridColumns(core::ui::ListLayoutSolution const& solution) noexcept {
    if (!solution.fullBleed || solution.safeRect.w >= solution.safeRect.h) {
        return 3;
    }
    return std::max(1, solution.gridColumns);
}

[[nodiscard]] std::string formatRenameInlineError(std::string_view key) {
    if (key.empty()) return {};
    std::string const translated = playback::i18n::lookup(key);
    if (!translated.empty() && translated != key) return translated;
    if (key == "playback.replayBrowser.renameEmptyError") return "文件名不能为空";
    if (key == "playback.replayBrowser.renameDuplicateError") return "已存在同名回放";
    return translated;
}

void drawPencilGlyph(ImDrawList* draw, ImVec2 center, float size, ImU32 color) {
    float const  half  = size * 0.44f;
    float const  thick = std::max(1.25f, size * 0.11f);
    ImVec2 const tip{center.x - half, center.y + half};
    ImVec2 const bodyEnd{center.x + half * 0.72f, center.y - half * 0.72f};
    ImVec2 const eraserEnd{center.x + half, center.y - half};
    ImVec2 const perp{half * 0.34f, half * 0.34f};
    draw->AddLine(tip, {tip.x + half * 0.45f, tip.y - half * 0.10f}, color, thick);
    draw->AddLine(tip, {tip.x + half * 0.10f, tip.y - half * 0.45f}, color, thick);
    ImVec2 const p1{tip.x + half * 0.45f, tip.y - half * 0.10f};
    ImVec2 const p2{bodyEnd.x + perp.x, bodyEnd.y + perp.y};
    ImVec2 const p3{bodyEnd.x - perp.x, bodyEnd.y - perp.y};
    ImVec2 const p4{tip.x + half * 0.10f, tip.y - half * 0.45f};
    draw->AddQuad(p1, p2, p3, p4, color, thick);
    ImVec2 const e1{eraserEnd.x + perp.x, eraserEnd.y + perp.y};
    ImVec2 const e2{eraserEnd.x - perp.x, eraserEnd.y - perp.y};
    draw->AddLine(p2, e1, color, thick);
    draw->AddLine(p3, e2, color, thick);
    draw->AddLine(e1, e2, color, thick);
}

[[nodiscard]] std::string formatVersionTag(std::string_view version) {
    std::string_view const trimmed = trimView(version);
    if (trimmed.empty()) return {};
    if (std::isdigit(static_cast<unsigned char>(trimmed.front()))) {
        std::string result;
        result.reserve(trimmed.size() + 1);
        result.push_back('v');
        result.append(trimmed);
        return result;
    }
    return std::string(trimmed);
}

[[nodiscard]] float uiScaleFor(core::ui::UiMetrics const& uiMetrics) noexcept {
    return (std::isfinite(uiMetrics.scale) && uiMetrics.scale > 0.25f) ? uiMetrics.scale : 1.0f;
}

[[nodiscard]] float footerHeight(core::ui::ListLayoutSolution const& solution, float scale) noexcept {
    if (solution.fullBleed) return 0.0f;
    return std::min(std::round(32.0f * scale), solution.gridRect.h);
}

[[nodiscard]] core::ui::RectF
applyFloatingPanelLayout(core::ui::ListLayoutSolution& solution, core::ui::UiMetrics const& uiMetrics) {
    if (solution.fullBleed || solution.safeRect.empty()) {
        return solution.safeRect;
    }

    float const scale     = uiScaleFor(uiMetrics);
    float const minMargin = std::round(24.0f * scale);
    float const maxPanelW = std::min(solution.safeRect.w * 0.86f, solution.safeRect.w - minMargin * 2.0f);
    float const panelW    = std::max(std::min(solution.safeRect.w, 320.0f), maxPanelW);
    float const panelH    = std::max(
        std::min(solution.safeRect.h, 240.0f),
        std::min(solution.safeRect.h * 0.90f, solution.safeRect.h - minMargin * 2.0f)
    );
    core::ui::RectF const panelRect{
        std::round(solution.safeRect.x + (solution.safeRect.w - panelW) * 0.5f),
        std::round(solution.safeRect.y + (solution.safeRect.h - panelH) * 0.5f),
        std::round(panelW),
        std::round(panelH),
    };

    float const topBarH = std::min(solution.topBarRect.h, panelRect.h);
    solution.topBarRect = {panelRect.x, panelRect.y, panelRect.w, topBarH};
    solution.gridRect   = {
        panelRect.x,
        solution.topBarRect.bottom(),
        panelRect.w,
        std::max(0.0f, panelRect.bottom() - solution.topBarRect.bottom()),
    };

    if (solution.layoutClass == core::ui::LayoutClass::Medium) {
        solution.gridColumns = 2;
    } else {
        int const rawCols    = static_cast<int>(std::floor(panelRect.w / (290.0f * scale)));
        int const maxCols    = (solution.layoutClass == core::ui::LayoutClass::Expanded) ? 3 : 4;
        solution.gridColumns = std::clamp(rawCols, 2, maxCols);
    }

    if (solution.detailPresentation == core::ui::SurfacePresentation::ModalDialog && !solution.detailRect.empty()) {
        float const maxModalW = std::max(280.0f, panelRect.w - std::round(32.0f * scale));
        float const maxModalH = std::max(240.0f, panelRect.h - std::round(32.0f * scale));
        float const modalW    = std::min(solution.detailRect.w, maxModalW);
        float const modalH    = std::min(solution.detailRect.h, maxModalH);
        solution.detailRect   = {
            std::round(panelRect.x + (panelRect.w - modalW) * 0.5f),
            std::round(panelRect.y + (panelRect.h - modalH) * 0.5f),
            std::round(modalW),
            std::round(modalH),
        };
    } else if ((solution.detailPresentation == core::ui::SurfacePresentation::DockedPane
                || solution.detailPresentation == core::ui::SurfacePresentation::SideSheet)
               && !solution.detailRect.empty()) {
        float const detailW = std::min(solution.detailRect.w, std::max(220.0f, panelRect.w * 0.45f));
        solution.detailRect = {
            std::round(panelRect.right() - detailW),
            solution.gridRect.y,
            std::round(detailW),
            solution.gridRect.h,
        };
        if (solution.detailPresentation == core::ui::SurfacePresentation::DockedPane) {
            solution.gridRect.w = std::max(0.0f, solution.detailRect.x - solution.gridRect.x);
        }
    }

    solution.safeRect = panelRect;
    return panelRect;
}

[[nodiscard]] float textOpticalOffsetY() noexcept { return -std::round(ImGui::GetFontSize() * 0.05f); }

[[nodiscard]] std::string friendlyReplaysLocationLabel() {
    auto const& catalog = playback::i18n::Catalog::instance();
    if (catalog.hasKey("browser.local_replays")) {
        return playback::i18n::tr("browser.local_replays");
    }
    if (catalog.hasKey("playback.replayBrowser.localReplays")) {
        return playback::i18n::tr("playback.replayBrowser.localReplays");
    }
    return catalog.activeLocale().starts_with("zh") ? "本地回放" : "Local Replays";
}

[[nodiscard]] std::string formatSize(std::uintmax_t bytes) {
    constexpr std::array<char const*, 4> units{"B", "KB", "MB", "GB"};
    double                               size = static_cast<double>(bytes);
    std::size_t                          unit = 0;
    while (size >= 1024.0 && unit + 1 < units.size()) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(1) << size << ' ' << units[unit];
    return stream.str();
}

[[nodiscard]] std::string formatDurationCompact(playback::state::ReplayBrowserEntry const& replay) {
    int const rawTicks = replay.totalTicks > 0 ? replay.totalTicks : replay.durationTicks;
    if (!replay.canOpen && rawTicks <= 0) return "--:--";
    int const            totalSeconds = std::max(0, rawTicks / 20);
    int const            hours        = totalSeconds / 3600;
    int const            minutes      = (totalSeconds % 3600) / 60;
    int const            seconds      = totalSeconds % 60;
    std::array<char, 32> buf{};
    if (hours > 0) {
        std::snprintf(buf.data(), buf.size(), "%d:%02d:%02d", hours, minutes, seconds);
    } else {
        std::snprintf(buf.data(), buf.size(), "%02d:%02d", minutes, seconds);
    }
    return buf.data();
}

[[nodiscard]] std::string formatModifiedTime(std::filesystem::file_time_type const& time, bool compact = false) {
    if (time == std::filesystem::file_time_type{}) return "playback.replayBrowser.unknown"_tr();
    auto const sysTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        time - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()
    );
    std::time_t const    t  = std::chrono::system_clock::to_time_t(sysTime);
    std::tm const        tm = playback::utils::localTime(t);
    std::array<char, 64> buf{};
    std::strftime(buf.data(), buf.size(), compact ? "%m-%d %H:%M" : "%Y-%m-%d %H:%M", &tm);
    return buf.data();
}

[[nodiscard]] float textWidth(std::string_view text) {
    if (text.empty()) return 0.0f;
    return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

[[nodiscard]] ImWchar firstCodepoint(char const* text) {
    auto const* bytes = reinterpret_cast<unsigned char const*>(text);
    if ((bytes[0] & 0x80u) == 0) return bytes[0];
    if ((bytes[0] & 0xe0u) == 0xc0u) {
        return static_cast<ImWchar>(((bytes[0] & 0x1fu) << 6) | (bytes[1] & 0x3fu));
    }
    return static_cast<ImWchar>(((bytes[0] & 0x0fu) << 12) | ((bytes[1] & 0x3fu) << 6) | (bytes[2] & 0x3fu));
}

[[nodiscard]] ImFontGlyph const* iconGlyph(char const* icon) {
    auto* baked = ImGui::GetFontBaked();
    return baked ? baked->FindGlyphNoFallback(firstCodepoint(icon)) : nullptr;
}

[[nodiscard]] float iconVisualWidth(char const* icon) {
    if (auto const* glyph = iconGlyph(icon)) return glyph->X1 - glyph->X0;
    return ImGui::CalcTextSize(icon).x;
}

[[nodiscard]] float iconDrawX(char const* icon, float visualLeft) {
    if (auto const* glyph = iconGlyph(icon)) return visualLeft - glyph->X0;
    return visualLeft;
}

[[nodiscard]] float centeredIconX(char const* icon, float minimumX, float maximumX) {
    float const visualLeft = minimumX + (maximumX - minimumX - iconVisualWidth(icon)) * 0.5f;
    return iconDrawX(icon, visualLeft);
}

[[nodiscard]] float centeredIconY(char const* icon, float minimumY, float maximumY) {
    if (auto const* glyph = iconGlyph(icon)) {
        return minimumY + (maximumY - minimumY - (glyph->Y1 - glyph->Y0)) * 0.5f - glyph->Y0;
    }
    return minimumY + (maximumY - minimumY - ImGui::CalcTextSize(icon).y) * 0.5f;
}

[[nodiscard]] float sharedIconBaselineY(float minimumY, float maximumY) {
    return minimumY + (maximumY - minimumY - ImGui::GetFontSize()) * 0.5f;
}

[[nodiscard]] float
iconLabelWidth(char const* icon, std::string_view text, float gap, char const* trailingIcon = nullptr) {
    float const leadingGap    = text.empty() ? 0.0f : gap;
    float const trailingGap   = trailingIcon ? gap : 0.0f;
    float const trailingWidth = trailingIcon ? iconVisualWidth(trailingIcon) : 0.0f;
    return iconVisualWidth(icon) + leadingGap + textWidth(text) + trailingGap + trailingWidth;
}

[[nodiscard]] std::string ellipsizeText(std::string_view text, float maxWidth) {
    if (text.empty() || maxWidth <= 0.0f) return {};
    if (textWidth(text) <= maxWidth) return std::string(text);

    constexpr std::string_view ellipsis = "...";
    float const                ellW     = textWidth(ellipsis);
    if (ellW >= maxWidth) return std::string(ellipsis);

    // Trim at UTF-8 codepoint boundaries so multibyte characters are never split.
    std::size_t len = text.size();
    while (len > 0) {
        --len;
        while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xc0u) == 0x80u) {
            --len;
        }
        if (textWidth(text.substr(0, len)) + ellW <= maxWidth) {
            std::string result(text.substr(0, len));
            result += ellipsis;
            return result;
        }
    }
    return std::string(ellipsis);
}

void drawEllipsizedText(std::string_view text, ImVec2 pos, float clipRight, ImU32 color) {
    float const maxWidth = clipRight - pos.x;
    if (text.empty() || maxWidth <= 0.0f) return;
    std::string const fitted = ellipsizeText(text, maxWidth);
    ImVec4 const      clip{pos.x, pos.y - 2.0f, clipRight, pos.y + ImGui::GetFontSize() + 4.0f};
    ImGui::GetWindowDrawList()->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        pos,
        color,
        fitted.data(),
        fitted.data() + fitted.size(),
        0.0f,
        &clip
    );
}

void drawIconEllipsizedText(
    char const*      icon,
    std::string_view text,
    ImVec2           pos,
    float            clipRight,
    ImU32            iconColor,
    ImU32            textColor,
    float            gap
) {
    if (clipRight <= pos.x) return;
    float const iconW = iconVisualWidth(icon);
    ImGui::GetWindowDrawList()
        ->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(icon, pos.x), pos.y}, iconColor, icon);
    drawEllipsizedText(text, {pos.x + iconW + gap, pos.y + textOpticalOffsetY()}, clipRight, textColor);
}

void drawRoundedVerticalGradient(
    ImDrawList* draw,
    ImVec2      pMin,
    ImVec2      pMax,
    ImU32       colTop,
    ImU32       colBottom,
    float       rounding,
    ImDrawFlags roundFlags
) {
    int const vtxStart = draw->VtxBuffer.Size;
    draw->AddRectFilled(pMin, pMax, IM_COL32_WHITE, rounding, roundFlags);
    int const   vtxEnd = draw->VtxBuffer.Size;
    float const invH   = (pMax.y > pMin.y) ? (1.0f / (pMax.y - pMin.y)) : 0.0f;
    for (int i = vtxStart; i < vtxEnd; ++i) {
        auto&       vtx = draw->VtxBuffer[i];
        float const t   = std::clamp((vtx.pos.y - pMin.y) * invH, 0.0f, 1.0f);
        vtx.col         = playback::editor::ui::lerpColor(colTop, colBottom, t);
    }
}

void drawTopHighlight(ImDrawList* draw, ImVec2 pMin, ImVec2 pMax, float rounding, ImU32 color) {
    if (pMax.x - pMin.x <= 4.0f || pMax.y - pMin.y <= 3.0f) return;
    draw->PushClipRect({pMin.x, pMin.y}, {pMax.x, pMin.y + 1.75f}, true);
    draw->AddRect(
        {pMin.x + 0.5f, pMin.y + 0.5f},
        {pMax.x - 0.5f, pMax.y - 0.5f},
        color,
        rounding,
        ImDrawFlags_RoundCornersTop,
        1.0f
    );
    draw->PopClipRect();
}

void drawCornerPill(
    ImDrawList*      draw,
    ImVec2           topLeft,
    std::string_view text,
    ImU32            bgColor,
    ImU32            borderColor,
    ImU32            textColor,
    float            padX,
    float            padY,
    float            rounding
) {
    ImVec2 const ts   = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    ImVec2 const pMin = topLeft;
    ImVec2 const pMax{topLeft.x + ts.x + padX * 2.0f, topLeft.y + ts.y + padY * 2.0f};
    draw->AddRectFilled(pMin, pMax, bgColor, rounding);
    if ((borderColor & IM_COL32_A_MASK) != 0) {
        draw->AddRect(pMin, pMax, borderColor, rounding, 0, 1.0f);
    }
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {pMin.x + padX, pMin.y + padY + textOpticalOffsetY()},
        textColor,
        text.data(),
        text.data() + text.size()
    );
}

[[nodiscard]] ImVec2 measureCornerPill(std::string_view text, float padX, float padY) {
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    return {std::ceil(ts.x + padX * 2.0f), std::ceil(ts.y + padY * 2.0f)};
}

[[nodiscard]] ImVec2 measureDotPill(std::string_view text, float padX, float padY, float dotDiameter, float dotGap) {
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    return {std::ceil(padX * 2.0f + dotDiameter + dotGap + ts.x), std::ceil(std::max(ts.y, dotDiameter) + padY * 2.0f)};
}

void drawDotPill(
    ImDrawList*      draw,
    ImVec2           topLeft,
    ImU32            dotColor,
    std::string_view text,
    ImU32            bgColor,
    ImU32            borderColor,
    ImU32            textColor,
    float            padX,
    float            padY,
    float            dotDiameter,
    float            dotGap,
    float            maxWidth = 0.0f
) {
    ImVec2 const rawSz = measureDotPill(text, padX, padY, dotDiameter, dotGap);
    float const  pillW = (maxWidth > 0.0f) ? std::min(rawSz.x, maxWidth) : rawSz.x;
    float const  pillH = rawSz.y;
    float const  pillR = pillH * 0.5f;
    ImVec2 const pMin  = topLeft;
    ImVec2 const pMax{topLeft.x + pillW, topLeft.y + pillH};

    draw->AddRectFilled(pMin, pMax, bgColor, pillR);
    if ((borderColor & IM_COL32_A_MASK) != 0) {
        draw->AddRect(pMin, pMax, borderColor, pillR, 0, 1.0f);
    }

    float const  dotR = dotDiameter * 0.5f;
    ImVec2 const dotCenter{pMin.x + padX + dotR, pMin.y + pillH * 0.5f};
    draw->AddCircleFilled(dotCenter, dotR, dotColor, 16);

    float const  textX = pMin.x + padX + dotDiameter + dotGap;
    float const  clipR = pMax.x - padX;
    ImVec2 const ts    = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    float const  textY = pMin.y + (pillH - ts.y) * 0.5f + textOpticalOffsetY();
    if (clipR > textX) {
        drawEllipsizedText(text, {textX, textY}, clipR, textColor);
    }
}

void drawActivityDot(ImDrawList* draw, ImVec2 buttonMax, float buttonMinY, float scale, ImU32 backdropColor) {
    float const  dotR = std::max(2.5f, std::round(2.5f * scale));
    ImVec2 const pos{buttonMax.x - std::round(5.0f * scale), buttonMinY + std::round(5.0f * scale)};
    draw->AddCircleFilled(pos, dotR + 1.25f, backdropColor, 16);
    draw->AddCircleFilled(pos, dotR, theme::kAccent, 16);
}

void tooltip(char const* text) {
    if (!playback::editor::ui::metrics::activeUiMetrics().enableHoverTooltips) return;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", text);
}

[[nodiscard]] std::string sortLabel(browser::BrowserSort sort) {
    switch (sort) {
    case browser::BrowserSort::ReplayName:
        return "playback.replayBrowser.sort.name"_tr();
    case browser::BrowserSort::WorldName:
        return "playback.replayBrowser.sort.world"_tr();
    case browser::BrowserSort::Duration:
        return "playback.replayBrowser.sort.duration"_tr();
    case browser::BrowserSort::FileSize:
        return "playback.replayBrowser.sort.size"_tr();
    default:
        return "playback.replayBrowser.sort.date"_tr();
    }
}

[[nodiscard]] std::string filterLabel(browser::ReplayFilter filter) {
    switch (filter) {
    case browser::ReplayFilter::Playable:
        return "playback.replayBrowser.filter.playable"_tr();
    case browser::ReplayFilter::Broken:
        return "playback.replayBrowser.filter.broken"_tr();
    default:
        return "playback.replayBrowser.filter.all"_tr();
    }
}

[[nodiscard]] std::string compatModeLabel(playback::core::format::ReplayCompatibilityMode mode) {
    using playback::core::format::ReplayCompatibilityMode;
    switch (mode) {
    case ReplayCompatibilityMode::SameProtocol:
        return "playback.replayBrowser.compat.sameProtocol"_tr();
    case ReplayCompatibilityMode::Upgrade:
        return "playback.replayBrowser.compat.upgradeMode"_tr();
    case ReplayCompatibilityMode::Downgrade:
        return "playback.replayBrowser.compat.downgradeMode"_tr();
    case ReplayCompatibilityMode::Incompatible:
    default:
        return "playback.replayBrowser.compat.incompatibleMode"_tr();
    }
}

[[nodiscard]] std::string compatBadgeText(playback::core::format::ReplayCompatibilityMode mode) {
    if (mode == playback::core::format::ReplayCompatibilityMode::Upgrade) {
        return "playback.replayBrowser.compat.upgradeBadge"_tr();
    }
    return "playback.replayBrowser.compat.downgradeBadge"_tr();
}

struct ReplayStatusInfo {
    ImU32       dotColor;
    std::string pillLabel;
    std::string stateLabel;
    std::string versionTag;
    std::string compatNote;
};

[[nodiscard]] ReplayStatusInfo replayStatusInfo(playback::state::ReplayBrowserEntry const& replay) {
    using playback::core::format::ReplayCompatibilityMode;
    std::string const verTag = formatVersionTag(replay.gameVersion);
    if (!replay.canOpen) {
        std::string broken = "playback.replayBrowser.compat.brokenBadge"_tr();
        std::string pill   = broken;
        return ReplayStatusInfo{
            kDotBroken,
            std::move(pill),
            std::move(broken),
            verTag,
            compatModeLabel(replay.compatibilityMode),
        };
    }
    if (replay.compatibilityMode == ReplayCompatibilityMode::Upgrade
        || replay.compatibilityMode == ReplayCompatibilityMode::Downgrade) {
        std::string badge = compatBadgeText(replay.compatibilityMode);
        std::string pill  = verTag.empty() ? badge : (badge + " " + verTag);
        return ReplayStatusInfo{
            kDotCrossVersion,
            std::move(pill),
            std::move(badge),
            verTag,
            compatModeLabel(replay.compatibilityMode),
        };
    }
    std::string playable = "playback.replayBrowser.compat.playableBadge"_tr();
    std::string pill     = verTag.empty() ? playable : verTag;
    return ReplayStatusInfo{
        kDotPlayable,
        std::move(pill),
        std::move(playable),
        verTag,
        compatModeLabel(replay.compatibilityMode),
    };
}

[[nodiscard]] ImU32 compatModeColor(playback::core::format::ReplayCompatibilityMode mode) {
    using playback::core::format::ReplayCompatibilityMode;
    switch (mode) {
    case ReplayCompatibilityMode::Upgrade:
        return IM_COL32(0x8c, 0xc4, 0xff, 0xff);
    case ReplayCompatibilityMode::Downgrade:
        return theme::kButtonWarningText;
    case ReplayCompatibilityMode::Incompatible:
        return theme::kButtonDangerText;
    case ReplayCompatibilityMode::SameProtocol:
    default:
        return kDotPlayable;
    }
}

[[nodiscard]] float measureButtonWidth(
    char const*      icon,
    std::string_view text,
    float            padX,
    float            iconGap,
    float            minWidth,
    char const*      trailingIcon = nullptr
) {
    float contentW = 0.0f;
    if (icon && *icon) {
        contentW = iconLabelWidth(icon, text, iconGap, trailingIcon);
    } else {
        contentW = textWidth(text);
    }
    return std::max(minWidth, std::ceil(contentW + padX * 2.0f));
}

int replayDialogActions(
    std::string_view            cancel,
    std::string_view            action,
    playback::ui::ButtonVariant variant,
    bool                        enabled = true
) {
    using namespace playback::ui;
    float const font = ImGui::GetFontSize();
    float const unit = ctx().theme.unit();
    float const gap  = std::round(12.0f * unit);
    float const h    = std::max(2.3f * font, ctx().uiMetrics.minHitSizePx);
    ImGui::Dummy({0.0f, std::round(8.0f * unit)});
    // Use the whole footer, including the space under the dialog's title badge.
    ImGui::SetCursorPosX(ImGui::GetCursorStartPos().x);
    float const avail = std::max(1.0f, std::floor(ImGui::GetContentRegionAvail().x));
    float const endX  = ImGui::GetCursorPosX() + avail;
    auto        width = [&](std::string_view label) {
        return std::min(avail, std::ceil(std::max(5.5f * font, textWidth(label) + 2.6f * font)));
    };
    bool const  stack   = width(cancel) + gap + width(action) > avail;
    float const cancelW = stack ? avail : width(cancel);
    float const actionW = stack ? avail : width(action);
    ImGui::SetCursorPosX(endX - cancelW - (stack ? 0.0f : gap + actionW));
    bool const cancelled =
        button("##rb-cancel", ButtonProps{.label = cancel, .explicitWidthPx = cancelW, .explicitHeightPx = h});
    if (stack) {
        ImGui::SetCursorPos(
            {endX - actionW, ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + std::round(10.0f * unit)}
        );
    } else {
        ImGui::SameLine(0.0f, gap);
    }
    if (button(
            "##rb-confirm",
            ButtonProps{
                .label            = action,
                .variant          = variant,
                .enabled          = enabled,
                .explicitWidthPx  = actionW,
                .explicitHeightPx = h
            }
        ))
        return 1;
    if (cancelled) return 0;
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        if (enabled && variant == ButtonVariant::Primary
            && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
            return 1;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            playback::editor::ui::widgets::consumeEscape();
            return 0;
        }
    }
    return -1;
}

bool beginAnchoredPopup(
    char const*            popupId,
    ImVec2                 buttonMin,
    ImVec2                 buttonMax,
    core::ui::RectF const& safeRect,
    float                  minWidth,
    float                  minItemHeight
) {
    constexpr float popupGap = 4.0f;
    float const     maxW     = std::max(1.0f, safeRect.w - 8.0f);
    float const     popupW   = std::min(std::max(buttonMax.x - buttonMin.x, minWidth), maxW);
    float const     x =
        std::clamp(buttonMin.x, safeRect.x + 4.0f, std::max(safeRect.x + 4.0f, safeRect.right() - popupW - 4.0f));
    float const y    = buttonMax.y + popupGap;
    float const maxH = std::max(minItemHeight * 2.0f, safeRect.bottom() - y - popupGap);

    ImGui::SetNextWindowPos({x, y}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({popupW, 0.0f}, {popupW, maxH});
    ImVec2 const padding = ImGui::GetStyle().WindowPadding;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::kSurfaceRaised);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(padding.x), std::round(padding.y)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    bool const open = ImGui::BeginPopup(popupId, ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    return open;
}

bool popupIconMenuItem(char const* id, char const* icon, std::string_view text, float itemHeight, float iconGap) {
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, theme::kSurfaceHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, theme::kSurfaceActive);
    bool const clicked =
        ImGui::Selectable(id, false, ImGuiSelectableFlags_None, {ImGui::GetContentRegionAvail().x, itemHeight});
    ImGui::PopStyleColor(2);

    ImVec2 const pMin  = ImGui::GetItemRectMin();
    ImVec2 const pMax  = ImGui::GetItemRectMax();
    float const  padX  = std::round(ImGui::GetFontSize() * 0.45f);
    ImDrawList*  draw  = ImGui::GetWindowDrawList();
    float const  iconY = sharedIconBaselineY(pMin.y, pMax.y);
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {iconDrawX(icon, pMin.x + padX), iconY},
        theme::kTextSecondary,
        icon
    );
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {pMin.x + padX + iconVisualWidth(icon) + iconGap,
         pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
        theme::kText,
        text.data(),
        text.data() + text.size()
    );
    return clicked;
}

void drawPlayCircleOverlay(ImDrawList* draw, ImVec2 center, float radius, float visibility, bool hovered) {
    if (visibility <= 0.01f) return;
    int const bgAlpha     = static_cast<int>(std::lround(visibility * (hovered ? 205.0f : 165.0f)));
    int const borderAlpha = static_cast<int>(std::lround(visibility * (hovered ? 180.0f : 100.0f)));
    int const iconAlpha   = static_cast<int>(std::lround(visibility * 245.0f));
    draw->AddCircleFilled(center, radius, IM_COL32(0x0d, 0x10, 0x16, bgAlpha), 32);
    draw->AddCircle(
        center,
        radius,
        hovered ? theme::withAlpha(theme::kAccent, borderAlpha) : IM_COL32(0xff, 0xff, 0xff, borderAlpha),
        32,
        1.25f
    );
    // Optical nudge right so the play triangle feels centered in the circle.
    float const nudge = std::max(1.0f, radius * 0.08f);
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {
            centeredIconX(ICON_PLAY, center.x - radius, center.x + radius) + nudge,
            centeredIconY(ICON_PLAY, center.y - radius, center.y + radius),
        },
        IM_COL32(0xff, 0xff, 0xff, iconAlpha),
        ICON_PLAY
    );
}

struct ListColumnLayout {
    float padX;
    float thumbX;
    float thumbW;
    float thumbH;
    float nameX;
    float nameW;
    bool  showDuration;
    float durationX;
    float durationW;
    bool  showSize;
    float sizeX;
    float sizeW;
    bool  showVersion;
    float versionX;
    float versionW;
    bool  showModified;
    float modifiedX;
    float modifiedW;
    float moreCenterX;
    float moreVisualSize;
};

[[nodiscard]] ListColumnLayout computeListColumns(float rowW, float scale) {
    float const rowPadX  = std::round(12.0f * scale);
    float const thumbW   = std::round(72.0f * scale);
    float const thumbH   = std::round(40.0f * scale);
    float const colGap   = std::round(16.0f * scale);
    float const moreVis  = std::round(28.0f * scale);
    float const durW     = std::round(74.0f * scale);
    float const sizeW    = std::round(84.0f * scale);
    float const verW     = std::round(124.0f * scale);
    float const modW     = std::round(140.0f * scale);
    float const minNameW = std::round(160.0f * scale);

    float const nameX     = rowPadX + thumbW + colGap;
    float const moreRight = rowW - rowPadX;
    float const moreLeft  = moreRight - moreVis;

    bool showDuration = true;
    bool showSize     = true;
    bool showVersion  = true;
    bool showModified = true;

    auto computeRightColumnsWidth = [&]() {
        float w = 0.0f;
        if (showDuration) w += durW + colGap;
        if (showSize) w += sizeW + colGap;
        if (showVersion) w += verW + colGap;
        if (showModified) w += modW + colGap;
        return w;
    };

    float const availForNameAndCols = std::max(0.0f, moreLeft - colGap - nameX);
    if (availForNameAndCols - computeRightColumnsWidth() < minNameW) showModified = false;
    if (availForNameAndCols - computeRightColumnsWidth() < minNameW) showSize = false;
    if (availForNameAndCols - computeRightColumnsWidth() < minNameW) showVersion = false;
    if (availForNameAndCols - computeRightColumnsWidth() < std::round(120.0f * scale)) showDuration = false;

    float rightCursor = moreLeft - colGap;
    float modifiedX   = 0.0f;
    float versionX    = 0.0f;
    float sizeX       = 0.0f;
    float durationX   = 0.0f;

    if (showModified) {
        rightCursor -= modW;
        modifiedX    = rightCursor;
        rightCursor -= colGap;
    }
    if (showVersion) {
        rightCursor -= verW;
        versionX     = rightCursor;
        rightCursor -= colGap;
    }
    if (showSize) {
        rightCursor -= sizeW;
        sizeX        = rightCursor;
        rightCursor -= colGap;
    }
    if (showDuration) {
        rightCursor -= durW;
        durationX    = rightCursor;
        rightCursor -= colGap;
    }

    float const nameW = std::max(40.0f, rightCursor - nameX);

    return ListColumnLayout{
        rowPadX,
        rowPadX,
        thumbW,
        thumbH,
        nameX,
        nameW,
        showDuration,
        durationX,
        durW,
        showSize,
        sizeX,
        sizeW,
        showVersion,
        versionX,
        verW,
        showModified,
        modifiedX,
        modW,
        moreLeft + moreVis * 0.5f,
        moreVis,
    };
}

} // namespace

void SelectReplayScreen::cancelPendingDetailOpen() {
    mPendingDetailReplayId.clear();
    mPendingDetailTimer = 0.0f;
}

void SelectReplayScreen::armPendingDetailOpen(std::string_view replayId) {
    mPendingDetailReplayId = std::string(replayId);
    mPendingDetailTimer    = std::clamp(ImGui::GetIO().MouseDoubleClickTime * 0.72f, 0.16f, 0.24f);
}

void SelectReplayScreen::importReplay() {
    cancelPendingDetailOpen();
    if (!playback::ui::traits().supportsFilePicker) return;
    playback::utils::requestPickReplayFile([pending = mPendingImport](std::optional<std::filesystem::path> picked) {
        if (!picked) return;
        std::lock_guard lock(pending->mutex);
        pending->path = std::move(*picked);
    });
}

void SelectReplayScreen::handleKeyboardShortcuts(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::UiMetrics const&          uiMetrics
) {
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;

    auto const& ui            = vm.uiState();
    bool const  overlayActive = solution.detailPresentation != core::ui::SurfacePresentation::Hidden;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        cancelPendingDetailOpen();
        if (ui.detailDrawerOpen && ui.renameDialogOpen) {
            vm.dispatch(browser::actions::CancelRename{});
            return;
        }
        if (ui.detailDrawerOpen && overlayActive) {
            vm.dispatch(browser::actions::SetDetailDrawerOpen{false});
            return;
        }
        vm.dispatch(browser::actions::Close{});
        return;
    }

    if (!uiMetrics.hasKeyboard || ImGui::GetIO().WantTextInput) return;

    if (ImGui::IsKeyPressed(ImGuiKey_F2, false) && ui.detailDrawerOpen && !ui.renameDialogOpen) {
        if (auto const sel = ui.selectedReplay(); sel && (*sel)->canOpen) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::OpenRenameDialog{});
            return;
        }
    }

    if ((ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_I, false))
        && ui.selectedReplay().has_value()) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::SetDetailDrawerOpen{!ui.detailDrawerOpen});
        return;
    }

    if ((ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        && ui.selectedReplay().has_value()) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenSelected{});
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) && !ui.selectedIds.empty()) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenDeleteDialog{});
        return;
    }

    if (overlayActive || ui.visibleIndices.empty()) return;

    int const cols =
        (solution.fullBleed || ui.viewMode == browser::BrowserViewMode::Grid) ? resolvedGridColumns(solution) : 1;
    int delta = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) delta = -1;
    else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) delta = 1;
    else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) delta = -cols;
    else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) delta = cols;

    if (delta != 0) {
        cancelPendingDetailOpen();
        std::size_t next  = 0;
        auto const& items = ui.replays();
        if (!ui.selectedIds.empty()) {
            std::size_t current = 0;
            if (ui.selectionAnchor && *ui.selectionAnchor < ui.visibleIndices.size()) {
                current = *ui.selectionAnchor;
            } else if (auto sel = ui.selectedReplay()) {
                for (std::size_t i = 0; i < ui.visibleIndices.size(); ++i) {
                    if (items[ui.visibleIndices[i]].replayId == (*sel)->replayId) {
                        current = i;
                        break;
                    }
                }
            }
            int const nextIdx =
                std::clamp(static_cast<int>(current) + delta, 0, static_cast<int>(ui.visibleIndices.size()) - 1);
            next = static_cast<std::size_t>(nextIdx);
        }
        vm.dispatch(browser::actions::SelectItem{items[ui.visibleIndices[next]].replayId, next, false, false});
    }
}

void SelectReplayScreen::draw(browser::ReplayBrowserViewModel& vm) {
    std::optional<std::filesystem::path> pendingImport;
    {
        std::lock_guard lock(mPendingImport->mutex);
        pendingImport = std::move(mPendingImport->path);
        mPendingImport->path.reset();
    }
    if (!vm.uiState().domain.visible) {
        cancelPendingDetailOpen();
        if (vm.uiState().detailDrawerOpen) {
            vm.dispatch(browser::actions::SetDetailDrawerOpen{false});
        }
        return;
    }
    if (pendingImport) {
        vm.dispatch(browser::actions::ImportReplayPath{std::move(*pendingImport)});
    }
    if (vm.uiState().snapshotRevision != mLastPrunedRevision) {
        mLastPrunedRevision = vm.uiState().snapshotRevision;
        cancelPendingDetailOpen();
        std::unordered_set<std::string_view> present;
        for (auto const& replay : vm.uiState().replays()) present.insert(replay.replayId);
        std::erase_if(mPreviewLoads, [&](auto const& entry) { return !present.contains(entry.first); });
    }

    mAnimator.beginFrame();
    theme::apply();

    auto const& io = ImGui::GetIO();
    auto        dm = playback::editor::ui::currentDisplayMetrics();
    if (dm.framebufferWidth <= 0.0f || dm.framebufferHeight <= 0.0f) {
        dm.framebufferWidth  = io.DisplaySize.x;
        dm.framebufferHeight = io.DisplaySize.y;
    }
    auto const uiMetrics = playback::editor::ui::currentUiMetrics();

    auto solveCurrentLayout = [&]() {
        core::ui::ListLayoutInput layoutInput{};
        layoutInput.displayMetrics = dm;
        layoutInput.uiMetrics      = uiMetrics;
        layoutInput.previousClass  = mLastLayoutClass;
        layoutInput.detailOpen     = vm.uiState().detailDrawerOpen;
        return core::ui::solveListLayout(layoutInput);
    };
    auto solution    = solveCurrentLayout();
    mLastLayoutClass = solution.layoutClass;
    auto panelRect   = applyFloatingPanelLayout(solution, uiMetrics);

    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin(
        "##replay-browser",
        nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize
            | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
            | ImGuiWindowFlags_NoBackground
    );
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(kFontScaleBody);

    bool const detailWasOpen = vm.uiState().detailDrawerOpen;
    handleKeyboardShortcuts(vm, solution, uiMetrics);

    // Advance desktop single-click detail timer after shortcuts so double-clicks never flash the modal.
    if (!mPendingDetailReplayId.empty()) {
        auto const& ui = vm.uiState();
        if (ui.detailDrawerOpen || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) || ui.deleteDialogOpen
            || ui.renameDialogOpen || ui.selectedIds.size() != 1 || !ui.isSelected(mPendingDetailReplayId)) {
            cancelPendingDetailOpen();
        } else {
            mPendingDetailTimer -= io.DeltaTime;
            if (mPendingDetailTimer <= 0.0f) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
            }
        }
    }

    if (vm.uiState().detailDrawerOpen != detailWasOpen) {
        solution  = solveCurrentLayout();
        panelRect = applyFloatingPanelLayout(solution, uiMetrics);
    }

    ImDrawList* const rootDraw = ImGui::GetWindowDrawList();
    float const       scale    = uiScaleFor(uiMetrics);
    float const       panelR   = std::round(12.0f * scale);
    if (solution.fullBleed) {
        rootDraw->AddRectFilled({0.0f, 0.0f}, io.DisplaySize, theme::kSurfaceCanvas);
        if (!solution.topBarRect.empty()) {
            rootDraw->AddRectFilled(
                {solution.topBarRect.x, solution.topBarRect.y},
                {solution.topBarRect.right(), solution.topBarRect.bottom()},
                theme::kSurfaceBase
            );
        }
    } else {
        float const footerH = footerHeight(solution, scale);

        // Light translucent scrim so the live game panorama stays clearly visible around the panel.
        rootDraw->AddRectFilled({0.0f, 0.0f}, io.DisplaySize, IM_COL32(0x06, 0x08, 0x0c, 0x58));

        // Soft drop shadow behind the floating glass panel.
        rootDraw->AddRectFilled(
            {panelRect.x, panelRect.y + 6.0f * scale},
            {panelRect.right(), panelRect.bottom() + 10.0f * scale},
            IM_COL32(0x00, 0x00, 0x00, 0x66),
            panelR + 2.0f * scale
        );

        // Solid dark obsidian floating panel fill.
        rootDraw->AddRectFilled(
            {panelRect.x, panelRect.y},
            {panelRect.right(), panelRect.bottom()},
            theme::kSurfaceCanvas,
            panelR
        );

        // Top-bar and footer tints painted with outer corner rounding only so child regions never bleed square corners.
        if (!solution.topBarRect.empty()) {
            rootDraw->AddRectFilled(
                {panelRect.x, panelRect.y},
                {panelRect.right(), solution.topBarRect.bottom()},
                theme::kSurfaceBase,
                panelR,
                ImDrawFlags_RoundCornersTop
            );
        }
        if (footerH > 0.0f) {
            rootDraw->AddRectFilled(
                {panelRect.x, panelRect.bottom() - footerH},
                {panelRect.right(), panelRect.bottom()},
                theme::kSurfaceBase,
                panelR,
                ImDrawFlags_RoundCornersBottom
            );
        }
    }

    bool const overlayActive = solution.detailPresentation != core::ui::SurfacePresentation::Hidden;

    // Delay dimming brief operations so quick deletes do not flash the screen grey.
    mBusyTime           = vm.uiState().domain.busy() ? mBusyTime + io.DeltaTime : 0.0f;
    float const busyDim = std::clamp((mBusyTime - 0.3f) / 0.2f, 0.0f, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f - (1.0f - ImGui::GetStyle().DisabledAlpha) * busyDim);
    ImGui::BeginDisabled(vm.uiState().domain.busy());
    ImGui::PopStyleVar();

    mViewTransition = playback::editor::ui::advanceAnimation(mViewTransition, 1.0f, io.DeltaTime);

    drawTopBar(vm, solution, dm, uiMetrics, overlayActive);
    drawContentArea(vm, solution, dm, uiMetrics, overlayActive);
    if (!solution.fullBleed) {
        rootDraw->AddRect(
            {panelRect.x, panelRect.y},
            {panelRect.right(), panelRect.bottom()},
            IM_COL32(0xff, 0xff, 0xff, 0x26),
            panelR,
            0,
            1.0f
        );
        drawTopHighlight(
            rootDraw,
            {panelRect.x, panelRect.y},
            {panelRect.right(), panelRect.bottom()},
            panelR,
            theme::kTopHighlight
        );
    }
    if (vm.uiState().selectedIds.size() > 1 && !overlayActive) {
        drawMultiSelectBar(vm, solution, dm, uiMetrics);
    }
    drawDetailSurface(vm, solution, dm, uiMetrics);

    ImGui::EndDisabled();

    ImGui::SetWindowFontScale(kFontScaleBody);
    drawDeleteDialog(vm);
    if (!(vm.uiState().detailDrawerOpen && vm.uiState().renameDialogOpen)) {
        drawRenameDialog(vm);
    }

    ImGui::End();
}

void SelectReplayScreen::drawTopBar(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics,
    bool                                overlayActive
) {
    if (solution.topBarRect.empty()) return;

    float const scale              = uiScaleFor(uiMetrics);
    float const dp                 = dm.effectiveDpi();
    bool const  isCompact          = solution.fullBleed;
    bool const  isMedium           = solution.compactTopBar && !solution.fullBleed;
    bool const  supportsFilePicker = playback::ui::traits().supportsFilePicker;

    float const padX    = solution.horizontalMarginPx;
    float const gap     = std::round(isCompact ? (8.0f * dp) : (10.0f * scale));
    float const btnPadX = std::round(isCompact ? (11.0f * dp) : (12.0f * scale));
    float const iconGap = std::round(5.0f * scale);

    float const barW = solution.topBarRect.w;
    float const barH = solution.topBarRect.h;
    // Preserve >= 44dp touch ergonomics while keeping pointer controls sleek (~30-32dp).
    float const desiredH = isCompact ? std::max(44.0f * dp, uiMetrics.controlHeightPx)
                                     : std::max(std::round(30.0f * scale), uiMetrics.controlHeightPx);
    float const controlH = isCompact ? std::min(desiredH, std::max(34.0f * dp, barH - std::round(10.0f * dp)))
                                     : std::min(desiredH, std::max(24.0f, barH - std::round(10.0f * scale)));
    float const iconW    = controlH;
    float const ctrlY    = std::floor((barH - controlH) * 0.5f);

    ImGui::SetCursorPos({solution.topBarRect.x, solution.topBarRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGuiWindowFlags barFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (overlayActive) barFlags |= ImGuiWindowFlags_NoInputs;
    ImGui::BeginChild("##rb-topbar", {barW, barH}, false, barFlags);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const      barPos = ImGui::GetWindowPos();
    ImDrawList* const draw   = ImGui::GetWindowDrawList();
    draw->AddLine(
        {barPos.x, barPos.y + barH - 1.0f},
        {barPos.x + barW, barPos.y + barH - 1.0f},
        theme::kBorderSubtle,
        1.0f
    );

    std::string const backShort     = "playback.replayBrowser.navigation.backShort"_tr();
    std::string const title         = "playback.replayBrowser.title"_tr();
    std::string const countShort    = std::to_string(vm.uiState().visibleIndices.size());
    std::string const countVerbose  = "playback.replayBrowser.visibleCount"_tr(vm.uiState().visibleIndices.size());
    std::string const searchHint    = "playback.replayBrowser.navigation.search"_tr();
    std::string const filterLabelTx = "playback.replayBrowser.navigation.filter"_tr();
    std::string const sortLabelTx   = "playback.replayBrowser.navigation.sort"_tr();
    std::string const sortFilterTx  = sortLabelTx + " / " + filterLabelTx;
    std::string const importLabelTx = "playback.replayBrowser.navigation.import"_tr();
    std::string const gridLabelTx   = "playback.replayBrowser.navigation.grid"_tr();
    std::string const listLabelTx   = "playback.replayBrowser.navigation.list"_tr();

    float const titleScale = isMedium ? 1.10f : kFontScaleNavTitle;
    ImGui::SetWindowFontScale(titleScale);
    ImVec2 const titleSize = ImGui::CalcTextSize(title.c_str());

    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const  pillPadX       = std::round(8.0f * scale);
    float const  pillPadY       = std::round(2.5f * scale);
    ImVec2 const countShortSize = measureCornerPill(countShort, pillPadX, pillPadY);
    ImVec2 const countFullSize  = measureCornerPill(countVerbose, pillPadX, pillPadY);
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Progressive layout collapse so controls never overflow at any width.
    bool const showImportInline = !isCompact && supportsFilePicker;
    bool       showBackLabel    = !isMedium;
    bool       showTitle        = true;
    bool       showCountBadge   = true;
    bool       useVerboseCount  = !isCompact && !isMedium;
    bool       showSortLabel    = !isMedium;
    bool       showImportLabel  = !isMedium;
    bool       inlineSearch     = true;

    float const desiredSearchW = std::round((isCompact ? 180.0f : (isMedium ? 200.0f : 260.0f)) * scale);
    float const minSearchW     = std::round((isCompact ? 104.0f : 120.0f) * scale);

    auto measureLeft = [&]() {
        float w = showBackLabel ? measureButtonWidth(ICON_BACK, backShort, btnPadX, iconGap, iconW) : iconW;
        if (showTitle) w += gap + titleSize.x;
        if (showCountBadge) w += gap + (useVerboseCount ? countFullSize.x : countShortSize.x);
        return w;
    };

    auto measureSortW = [&]() {
        if (!showSortLabel) return iconW;
        std::string_view const lbl = isCompact ? std::string_view{filterLabelTx} : std::string_view{sortFilterTx};
        char const* const      tr  = isCompact ? nullptr : ICON_CHEVRON_DOWN;
        return measureButtonWidth(ICON_SORT, lbl, btnPadX, iconGap, iconW, tr);
    };

    auto measureImportW = [&]() {
        if (!showImportInline) return 0.0f;
        return showImportLabel ? measureButtonWidth(ICON_EXPORT, importLabelTx, btnPadX, iconGap, iconW) : iconW;
    };

    auto measureRightFixed = [&]() {
        float w     = 0.0f;
        int   count = 0;
        auto  add   = [&](float itemW) {
            if (itemW <= 0.0f) return;
            if (count > 0) w += gap;
            w += itemW;
            ++count;
        };
        add(measureSortW());
        if (showImportInline) add(measureImportW());
        add(iconW); // More overflow menu button.
        return w;
    };

    float const usableW = std::max(0.0f, barW - padX * 2.0f);
    auto        fits    = [&](float searchFloor) {
        float const searchNeed = inlineSearch ? (searchFloor + gap) : (iconW + gap);
        return measureLeft() + gap + searchNeed + measureRightFixed() <= usableW;
    };

    if (!fits(minSearchW)) useVerboseCount = false;
    if (!fits(minSearchW)) showSortLabel = false;
    if (!fits(minSearchW)) showImportLabel = false;
    if (!fits(minSearchW)) showBackLabel = false;
    if (!fits(minSearchW)) showCountBadge = false;
    if (!fits(minSearchW)) inlineSearch = false;
    if (!fits(0.0f)) showTitle = false;

    // Left group: borderless ghost back button + crisp title + quiet count pill.
    float       x     = padX;
    float const backW = showBackLabel ? measureButtonWidth(ICON_BACK, backShort, btnPadX, iconGap, iconW) : iconW;
    ImGui::SetCursorPos({x, ctrlY});
    if (playback::ui::button(
            "##rb-back",
            playback::ui::ButtonProps{
                .label            = showBackLabel ? std::string_view{backShort} : std::string_view{},
                .icon             = ICON_BACK,
                .variant          = playback::ui::ButtonVariant::Ghost,
                .explicitWidthPx  = backW,
                .explicitHeightPx = controlH,
            }
        )) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::Close{});
    }
    tooltip("playback.replayBrowser.navigation.back"_tr().c_str());
    x += backW;

    if (showTitle) {
        x += gap;
        ImGui::SetWindowFontScale(titleScale);
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {barPos.x + x, barPos.y + (barH - titleSize.y) * 0.5f + textOpticalOffsetY()},
            theme::kText,
            title.c_str()
        );
        x += titleSize.x;
        ImGui::SetWindowFontScale(kFontScaleBody);
    }

    if (showCountBadge) {
        x += gap;
        ImGui::SetWindowFontScale(kFontScaleBadge);
        std::string_view const badgeText =
            useVerboseCount ? std::string_view{countVerbose} : std::string_view{countShort};
        ImVec2 const badgeSize = useVerboseCount ? countFullSize : countShortSize;
        drawCornerPill(
            draw,
            {barPos.x + x, barPos.y + std::floor((barH - badgeSize.y) * 0.5f)},
            badgeText,
            IM_COL32(0xff, 0xff, 0xff, 0x0f), // rgba(255,255,255,0.06)
            IM_COL32(0, 0, 0, 0),
            theme::kTextSecondary,
            pillPadX,
            pillPadY,
            badgeSize.y * 0.5f
        );
        x += badgeSize.x;
        ImGui::SetWindowFontScale(kFontScaleBody);
    }

    // Center search bar and right group strictly clamped inside [x + gap, barW - padX].
    float const sortW      = measureSortW();
    float const importW    = measureImportW();
    float const rightFixed = measureRightFixed();
    float const rightStart = std::max(x + gap, barW - padX - rightFixed);
    float const centerMin  = x + gap;
    float const centerMax  = std::max(centerMin, rightStart - gap);
    float const centerSpan = std::max(0.0f, centerMax - centerMin);
    float const searchW    = inlineSearch ? std::clamp(centerSpan, 0.0f, desiredSearchW) : iconW;
    float const searchX    = inlineSearch ? (centerMin + std::floor((centerSpan - searchW) * 0.5f))
                                          : std::max(centerMin, rightStart - gap - iconW);

    if (inlineSearch && searchW >= 48.0f) {
        ImGui::SetCursorPos({searchX, ctrlY});
        std::string searchBuf = vm.uiState().searchQuery;
        if (playback::ui::searchBar(
                "##rb-search",
                searchBuf,
                playback::ui::SearchBarProps{
                    .hint      = searchHint,
                    .widthPx   = searchW,
                    .heightPx  = controlH,
                    .shape     = core::ui::ShapeRole::Md,
                    .clearable = true,
                }
            )) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::SetSearch{std::move(searchBuf)});
        }
    } else {
        ImGui::SetCursorPos({searchX, ctrlY});
        bool const searchClicked = playback::ui::iconButton(
            "##rb-search-btn",
            ICON_SEARCH,
            playback::ui::ButtonProps{
                .variant          = playback::ui::ButtonVariant::Ghost,
                .shape            = core::ui::ShapeRole::Md,
                .explicitWidthPx  = iconW,
                .explicitHeightPx = controlH,
            }
        );
        ImVec2 const sMin = ImGui::GetItemRectMin();
        ImVec2 const sMax = ImGui::GetItemRectMax();
        if (!vm.uiState().searchQuery.empty()) {
            drawActivityDot(draw, sMax, sMin.y, scale, theme::kSurfaceBase);
        }
        if (searchClicked) {
            cancelPendingDetailOpen();
            ImGui::OpenPopup("##rb-search-popup");
        }
        tooltip(searchHint.c_str());
        if (beginAnchoredPopup(
                "##rb-search-popup",
                sMin,
                sMax,
                solution.safeRect,
                std::round(220.0f * scale),
                controlH
            )) {
            float const popW      = ImGui::GetContentRegionAvail().x;
            std::string searchBuf = vm.uiState().searchQuery;
            if (playback::ui::searchBar(
                    "##rb-search-pop-input",
                    searchBuf,
                    playback::ui::SearchBarProps{
                        .hint      = searchHint,
                        .widthPx   = popW,
                        .heightPx  = controlH,
                        .shape     = core::ui::ShapeRole::Md,
                        .clearable = true,
                    }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::SetSearch{std::move(searchBuf)});
            }
            ImGui::EndPopup();
        }
    }
    float rx = rightStart;

    // Borderless ghost Sort & Filter button with luminous indicator dot when non-default.
    ImGui::SetCursorPos({rx, ctrlY});
    std::string_view const sortBtnLabel =
        showSortLabel ? (isCompact ? std::string_view{filterLabelTx} : std::string_view{sortFilterTx})
                      : std::string_view{};
    char const* const sortTrail   = (showSortLabel && !isCompact) ? ICON_CHEVRON_DOWN : nullptr;
    bool const        sortClicked = playback::ui::button(
        "##rb-sort",
        playback::ui::ButtonProps{
                   .label            = sortBtnLabel,
                   .icon             = ICON_SORT,
                   .trailingIcon     = sortTrail,
                   .variant          = playback::ui::ButtonVariant::Ghost,
                   .explicitWidthPx  = sortW,
                   .explicitHeightPx = controlH,
        }
    );
    ImVec2 const sortMin        = ImGui::GetItemRectMin();
    ImVec2 const sortMax        = ImGui::GetItemRectMax();
    auto const&  uiState        = vm.uiState();
    bool const   hasCustomQuery = uiState.filter != browser::ReplayFilter::All
                             || uiState.sortBy != browser::BrowserSort::LastModified || !uiState.sortDescending;
    if (hasCustomQuery) {
        drawActivityDot(draw, sortMax, sortMin.y, scale, theme::kSurfaceBase);
    }
    if (sortClicked) {
        cancelPendingDetailOpen();
        ImGui::OpenPopup("##rb-sort-menu");
    }
    tooltip(sortFilterTx.c_str());
    float const popItemH =
        uiMetrics.isTouch() ? std::max(44.0f * dp, uiMetrics.minHitSizePx) : std::round(28.0f * scale);
    ImVec2 const menuSpacing{ImGui::GetStyle().ItemSpacing.x, std::round(10.0f * (isCompact ? dp : scale))};
    if (beginAnchoredPopup(
            "##rb-sort-menu",
            sortMin,
            sortMax,
            solution.safeRect,
            std::round(190.0f * scale),
            popItemH
        )) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, menuSpacing);
        ImGui::TextDisabled("%s", filterLabelTx.c_str());
        for (auto filter :
             {browser::ReplayFilter::All, browser::ReplayFilter::Playable, browser::ReplayFilter::Broken}) {
            if (ImGui::MenuItem(filterLabel(filter).c_str(), nullptr, uiState.filter == filter)) {
                vm.dispatch(browser::actions::SetFilter{filter});
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("%s", sortLabelTx.c_str());
        for (auto sort :
             {browser::BrowserSort::LastModified,
              browser::BrowserSort::ReplayName,
              browser::BrowserSort::WorldName,
              browser::BrowserSort::Duration,
              browser::BrowserSort::FileSize}) {
            if (ImGui::MenuItem(sortLabel(sort).c_str(), nullptr, uiState.sortBy == sort)) {
                vm.dispatch(browser::actions::SetSort{sort, uiState.sortDescending});
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("playback.replayBrowser.sort.ascending"_tr().c_str(), nullptr, !uiState.sortDescending)) {
            vm.dispatch(browser::actions::SetSort{uiState.sortBy, false});
        }
        if (ImGui::MenuItem("playback.replayBrowser.sort.descending"_tr().c_str(), nullptr, uiState.sortDescending)) {
            vm.dispatch(browser::actions::SetSort{uiState.sortBy, true});
        }
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
    rx += sortW + gap;

    if (showImportInline) {
        ImGui::SetCursorPos({rx, ctrlY});
        if (playback::ui::button(
                "##rb-import",
                playback::ui::ButtonProps{
                    .label            = showImportLabel ? std::string_view{importLabelTx} : std::string_view{},
                    .icon             = ICON_EXPORT,
                    .variant          = playback::ui::ButtonVariant::Ghost,
                    .explicitWidthPx  = importW,
                    .explicitHeightPx = controlH,
                }
            )) {
            importReplay();
        }
        tooltip("playback.replayBrowser.navigation.importTooltip"_tr().c_str());
        rx += importW + gap;
    }

    // Borderless ghost More menu button consolidating view mode, compact import, refresh, and settings.
    ImGui::SetCursorPos({rx, ctrlY});
    bool const moreClicked = playback::ui::iconButton(
        "##rb-more",
        ICON_MORE,
        playback::ui::ButtonProps{
            .variant          = playback::ui::ButtonVariant::Ghost,
            .shape            = core::ui::ShapeRole::Md,
            .explicitWidthPx  = iconW,
            .explicitHeightPx = controlH,
        }
    );
    ImVec2 const moreMin = ImGui::GetItemRectMin();
    ImVec2 const moreMax = ImGui::GetItemRectMax();
    if (moreClicked) {
        cancelPendingDetailOpen();
        ImGui::OpenPopup("##rb-more-menu");
    }
    tooltip("playback.replayBrowser.navigation.settings"_tr().c_str());
    std::string const disablePacksLabel = "playback.replayBrowser.navigation.disableServerResourcePacks"_tr();
    float const       moreMinW          = std::max(
        std::round(220.0f * scale),
        std::ceil(
            textWidth(disablePacksLabel) + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
            + ImGui::GetStyle().WindowPadding.x * 2.0f + 16.0f
        )
    );
    if (beginAnchoredPopup("##rb-more-menu", moreMin, moreMax, solution.safeRect, moreMinW, popItemH)) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, menuSpacing);
        if (ImGui::MenuItem(gridLabelTx.c_str(), nullptr, uiState.viewMode == browser::BrowserViewMode::Grid)) {
            cancelPendingDetailOpen();
            if (uiState.viewMode != browser::BrowserViewMode::Grid) {
                vm.dispatch(browser::actions::SetViewMode{browser::BrowserViewMode::Grid});
                mViewTransition = 0.0f;
            }
        }
        if (ImGui::MenuItem(listLabelTx.c_str(), nullptr, uiState.viewMode == browser::BrowserViewMode::Details)) {
            cancelPendingDetailOpen();
            if (uiState.viewMode != browser::BrowserViewMode::Details) {
                vm.dispatch(browser::actions::SetViewMode{browser::BrowserViewMode::Details});
                mViewTransition = 0.0f;
            }
        }
        ImGui::Separator();
        if (isCompact && supportsFilePicker) {
            if (popupIconMenuItem("##rb-more-import", ICON_EXPORT, importLabelTx, popItemH, iconGap)) {
                importReplay();
            }
        }
        std::string const refreshLabel = "playback.replayBrowser.navigation.refresh"_tr();
        if (popupIconMenuItem("##rb-refresh", ICON_REFRESH, refreshLabel, popItemH, iconGap)) {
            vm.dispatch(browser::actions::Refresh{});
        }
        ImGui::Separator();
        auto* const storage = ImGui::GetStateStorage();
        auto const packsId = ImGui::GetID("##rb-disable-packs");
        if (ImGui::IsWindowAppearing()) {
            auto const prefs = configuration::PreferencesStore(game::activeContext()).loadReplayPreferences();
            storage->SetBool(packsId, prefs.disableServerResourcePacks);
        }
        bool disabled = storage->GetBool(packsId);
        if (ImGui::Checkbox(disablePacksLabel.c_str(), &disabled)) {
            storage->SetBool(packsId, disabled);
            vm.dispatch(browser::actions::SetDisableServerResourcePacks{disabled});
        }
        tooltip("playback.replayBrowser.navigation.disableServerResourcePacksHint"_tr().c_str());
        ImGui::Separator();
        ImGui::TextDisabled("%s", "playback.recordControls.indicatorPosition"_tr().c_str());
        using IndicatorPos          = configuration::RecordingIndicatorPosition;
        auto const       currentPos = screen::recordingIndicatorPosition();
        std::array const indicatorOptions{
            std::pair{IndicatorPos::TopRight, "playback.recordControls.indicatorTopRight"_tr()},
            std::pair{IndicatorPos::TopLeft,  "playback.recordControls.indicatorTopLeft"_tr() },
            std::pair{IndicatorPos::Hidden,   "playback.recordControls.indicatorHidden"_tr()  },
        };
        for (auto const& [pos, label] : indicatorOptions) {
            if (ImGui::MenuItem(label.c_str(), nullptr, currentPos == pos)) {
                screen::setRecordingIndicatorPosition(pos);
                configuration::PreferencesStore(game::activeContext()).saveRecordingIndicator(pos);
            }
        }
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }

    ImGui::EndChild();
}

void SelectReplayScreen::drawContentArea(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics,
    bool                                overlayActive
) {
    if (solution.gridRect.empty()) return;

    float const scale      = uiScaleFor(uiMetrics);
    float const footerH    = footerHeight(solution, scale);
    bool const  showFooter = footerH > 0.0f;
    float const bodyH      = std::max(0.0f, solution.gridRect.h - footerH);

    ImGui::SetCursorPos({solution.gridRect.x, solution.gridRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGuiWindowFlags bodyFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (overlayActive) bodyFlags |= ImGuiWindowFlags_NoInputs;
    ImGui::BeginChild("##rb-content-host", {solution.gridRect.w, solution.gridRect.h}, false, bodyFlags);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Main scrollable grid or list area.
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * mViewTransition);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
    ImGuiWindowFlags scrollFlags = ImGuiWindowFlags_None;
    if (solution.fullBleed) scrollFlags |= ImGuiWindowFlags_NoScrollbar;
    if (overlayActive) scrollFlags |= ImGuiWindowFlags_NoInputs;
    ImGui::BeginChild("##rb-scroll-area", {solution.gridRect.w, bodyH}, false, scrollFlags);
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(kFontScaleBody);

    auto const& ui = vm.uiState();
    if (ui.visibleIndices.empty()) {
        float const availW = ImGui::GetContentRegionAvail().x;
        float const availH = ImGui::GetContentRegionAvail().y;
        ImGui::SetWindowFontScale(kFontScaleEmptyIcon);
        ImVec2 const iconSz = ImGui::CalcTextSize(ICON_FILE_VIDEO);
        ImGui::SetWindowFontScale(kFontScaleBody);
        std::string const emptyLabel = "playback.replayBrowser.empty"_tr();
        ImVec2 const      labelSz    = ImGui::CalcTextSize(emptyLabel.c_str());

        float const centerY = std::max(24.0f, availH * 0.36f);
        ImGui::SetWindowFontScale(kFontScaleEmptyIcon);
        ImGui::SetCursorPos({std::max(0.0f, (availW - iconSz.x) * 0.5f), centerY});
        ImGui::TextDisabled("%s", ICON_FILE_VIDEO);
        ImGui::SetWindowFontScale(kFontScaleBody);

        ImGui::SetCursorPos(
            {std::max(0.0f, (availW - labelSz.x) * 0.5f), centerY + iconSz.y + std::round(10.0f * scale)}
        );
        ImGui::TextDisabled("%s", emptyLabel.c_str());

        if (playback::ui::traits().supportsFilePicker && ui.searchQuery.empty()
            && ui.filter == browser::ReplayFilter::All) {
            std::string const importFirst = "playback.replayBrowser.importFirst"_tr();
            float const btnH = uiMetrics.isTouch() ? std::max(44.0f * dm.effectiveDpi(), uiMetrics.controlHeightPx)
                                                   : std::round(34.0f * scale);
            float const btnW = measureButtonWidth(
                ICON_EXPORT,
                importFirst,
                std::round(14.0f * scale),
                std::round(6.0f * scale),
                std::round(140.0f * scale)
            );
            ImGui::SetCursorPos({
                std::max(0.0f, (availW - btnW) * 0.5f),
                centerY + iconSz.y + labelSz.y + std::round(24.0f * scale),
            });
            if (playback::ui::button(
                    "##rb-import-first",
                    playback::ui::ButtonProps{
                        .label            = importFirst,
                        .icon             = ICON_EXPORT,
                        .variant          = playback::ui::ButtonVariant::Primary,
                        .explicitWidthPx  = btnW,
                        .explicitHeightPx = btnH,
                    }
                )) {
                importReplay();
            }
        }
    } else if (solution.fullBleed || ui.viewMode == browser::BrowserViewMode::Grid) {
        drawGrid(vm, solution, dm, uiMetrics, overlayActive);
    } else {
        drawList(vm, solution, dm, uiMetrics, overlayActive);
    }

    // Clicking empty grid canvas clears selection and closes any pending detail open.
    if (!overlayActive && !ui.selectedIds.empty() && ImGui::IsWindowHovered()
        && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::ClearSelection{});
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(); // Alpha

    // Clean minimal desktop footer: hoverable path on left, muted stats on right.
    if (showFooter && footerH > 0.0f) {
        ImGui::SetCursorPos({0.0f, bodyH});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGuiWindowFlags footerFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        if (overlayActive) footerFlags |= ImGuiWindowFlags_NoInputs;
        ImGui::BeginChild("##rb-footer", {solution.gridRect.w, footerH}, false, footerFlags);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleMeta);

        ImVec2 const fPos  = ImGui::GetWindowPos();
        float const  fPadX = solution.horizontalMarginPx;
        ImGui::GetWindowDrawList()->AddLine(fPos, {fPos.x + solution.gridRect.w, fPos.y}, theme::kBorderSubtle, 1.0f);

        std::uintmax_t totalBytes{};
        auto const&    items = ui.replays();
        for (std::size_t idx : ui.visibleIndices) totalBytes += items[idx].fileSize;
        std::string const summaryText = formatSize(totalBytes) + " · " + sortLabel(ui.sortBy);
        float const       summaryW    = textWidth(summaryText);
        float const       summaryX    = std::max(fPos.x + fPadX, fPos.x + solution.gridRect.w - fPadX - summaryW);
        float const       textY       = fPos.y + (footerH - ImGui::GetFontSize()) * 0.5f;

        bool const        supportsReveal = playback::ui::traits().supportsRevealPath;
        auto const        replaysDir     = playback::utils::PathUtils::getReplaysDir();
        std::string const replayPath     = replaysDir.generic_string();
        std::string const shownPath      = supportsReveal ? replayPath : friendlyReplaysLocationLabel();
        float const       pathIconGap    = std::round(6.0f * scale);
        float const       pathMaxW       = std::max(0.0f, summaryX - std::round(16.0f * scale) - (fPos.x + fPadX));
        float const       pathHitW       = std::min(pathMaxW, iconLabelWidth(ICON_OPEN, shownPath, pathIconGap));

        bool pathHovered = false;
        if (pathHitW > 4.0f) {
            ImGui::SetCursorPos({fPadX, 0.0f});
            bool const pathClicked = ImGui::InvisibleButton("##rb-footer-path", {pathHitW, footerH});
            pathHovered            = !overlayActive && ImGui::IsItemHovered();
            if (supportsReveal) {
                if (pathHovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (pathClicked) playback::utils::revealInExplorer(replaysDir);
                tooltip("playback.replayBrowser.action.showInFolder"_tr().c_str());
            } else if (pathHovered && uiMetrics.enableHoverTooltips) {
                ImGui::SetTooltip("%s", replayPath.c_str());
            }
        }

        ImU32 const pathColor = (supportsReveal && pathHovered) ? theme::kTextSecondary : theme::kTextDim;
        drawIconEllipsizedText(
            ICON_OPEN,
            shownPath,
            {fPos.x + fPadX, textY},
            summaryX - std::round(16.0f * scale),
            pathColor,
            pathColor,
            pathIconGap
        );
        drawEllipsizedText(
            summaryText,
            {summaryX, textY + textOpticalOffsetY()},
            fPos.x + solution.gridRect.w - fPadX,
            theme::kTextDim
        );
        ImGui::EndChild();
    }

    ImGui::EndChild();
}

void SelectReplayScreen::drawMultiSelectBar(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics
) {
    auto const& ui = vm.uiState();
    if (solution.gridRect.empty() || ui.selectedIds.size() <= 1) return;

    float const scale     = uiScaleFor(uiMetrics);
    float const dp        = dm.effectiveDpi();
    bool const  isCompact = solution.fullBleed;
    float const unit      = isCompact ? dp : scale;

    std::uintmax_t selectedBytes{};
    for (auto const& item : ui.replays()) {
        if (ui.isSelected(item.replayId)) selectedBytes += item.fileSize;
    }

    std::string const summaryText =
        "playback.replayBrowser.selectedCount"_tr(ui.selectedIds.size()) + " · " + formatSize(selectedBytes);
    std::string const deleteLabel = "playback.replayBrowser.action.deleteSelected"_tr(ui.selectedIds.size());
    std::string const clearLabel  = "playback.replayBrowser.action.clearSelection"_tr();

    float const padX    = std::round(14.0f * unit);
    float const padY    = std::round(8.0f * unit);
    float const gap     = std::round(10.0f * unit);
    float const btnPadX = std::round(12.0f * unit);
    float const iconGap = std::round(6.0f * unit);
    float const btnH =
        isCompact ? std::max(std::round(36.0f * dp), uiMetrics.controlHeightPx) : std::round(30.0f * scale);

    ImGui::SetWindowFontScale(kFontScaleBody);
    float const delW     = measureButtonWidth(ICON_DELETE, deleteLabel, btnPadX, iconGap, std::round(96.0f * unit));
    float const clrW     = measureButtonWidth(nullptr, clearLabel, btnPadX, iconGap, std::round(64.0f * unit));
    float const summaryW = std::ceil(textWidth(summaryText));

    float const maxPillW = std::max(120.0f, solution.gridRect.w - std::round(24.0f * unit));
    float const desiredW = padX * 2.0f + summaryW + gap + delW + gap * 0.6f + clrW;
    float const pillW    = std::min(desiredW, maxPillW);
    float const pillH    = btnH + padY * 2.0f;
    float const pillR    = std::round(12.0f * unit);

    float const footerH = footerHeight(solution, scale);
    float const bottomM = std::round(18.0f * unit);
    float const pillX   = solution.gridRect.x + std::floor((solution.gridRect.w - pillW) * 0.5f);
    float const pillY =
        std::max(solution.gridRect.y + std::round(8.0f * unit), solution.gridRect.bottom() - footerH - bottomM - pillH);

    // Soft ambient drop shadow cast by the floating pill onto the grid canvas.
    ImDrawList* const parentDraw = ImGui::GetWindowDrawList();
    ImVec2 const      winPos     = ImGui::GetWindowPos();
    ImVec2 const      sMin{winPos.x + pillX, winPos.y + pillY};
    ImVec2 const      sMax{sMin.x + pillW, sMin.y + pillH};
    struct PillShadowPass {
        float spread;
        float offsetY;
        int   alpha;
    };
    constexpr std::array<PillShadowPass, 3> shadowPasses{
        {
         {3.0f, 2.0f, 0x2c},
         {8.0f, 4.0f, 0x1a},
         {16.0f, 7.0f, 0x0c},
         }
    };
    for (auto const& pass : shadowPasses) {
        float const s  = std::round(pass.spread * unit);
        float const oy = std::round(pass.offsetY * unit);
        parentDraw->AddRectFilled(
            {sMin.x - s, sMin.y - s * 0.4f + oy},
            {sMax.x + s, sMax.y + s + oy},
            IM_COL32(0x00, 0x00, 0x00, pass.alpha),
            pillR + s * 0.6f
        );
    }

    ImGui::SetCursorPos({pillX, pillY});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##rb-multi-select-pill",
        {pillW, pillH},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const      pMin = ImGui::GetWindowPos();
    ImVec2 const      pMax{pMin.x + pillW, pMin.y + pillH};
    ImDrawList* const draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(pMin, pMax, kSurfaceModalSheet, pillR);
    drawTopHighlight(draw, pMin, pMax, pillR, theme::kTopHighlight);
    draw->AddRect({pMin.x + 0.5f, pMin.y + 0.5f}, {pMax.x - 0.5f, pMax.y - 0.5f}, theme::kBorder, pillR, 0, 1.0f);

    float const btnGap   = std::round(gap * 0.6f);
    float const clrX     = pillW - padX - clrW;
    float const delX     = clrX - btnGap - delW;
    float const textMaxX = pMin.x + std::max(padX, delX - gap);

    if (textMaxX > pMin.x + padX + 16.0f) {
        float const textY = pMin.y + (pillH - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY();
        drawEllipsizedText(summaryText, {pMin.x + padX, textY}, textMaxX, theme::kText);
    }

    ImGui::SetCursorPos({std::max(padX, delX), padY});
    if (playback::ui::button(
            "##rb-multi-del",
            playback::ui::ButtonProps{
                .label            = deleteLabel,
                .icon             = ICON_DELETE,
                .variant          = playback::ui::ButtonVariant::Danger,
                .explicitWidthPx  = delW,
                .explicitHeightPx = btnH,
            }
        )) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenDeleteDialog{});
    }

    ImGui::SetCursorPos({std::max(padX, clrX), padY});
    if (playback::ui::button(
            "##rb-multi-clear",
            playback::ui::ButtonProps{
                .label            = clearLabel,
                .variant          = playback::ui::ButtonVariant::Ghost,
                .explicitWidthPx  = clrW,
                .explicitHeightPx = btnH,
            }
        )) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::ClearSelection{});
    }

    ImGui::EndChild();
}

void SelectReplayScreen::drawGrid(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics,
    bool                                overlayActive
) {
    float const scale   = uiScaleFor(uiMetrics);
    float const dp      = dm.effectiveDpi();
    float const padX    = solution.horizontalMarginPx;
    float const padY    = std::round(solution.fullBleed ? (10.0f * dp) : (18.0f * scale));
    float const gap     = solution.cardGapPx;
    int const   columns = resolvedGridColumns(solution);

    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);
    float const cardW =
        std::max(120.0f, std::floor((availW - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns)));

    float const baseFont = ImGui::GetFontSize();
    float const thumbH   = std::round(cardW * 9.0f / 16.0f);
    float const footPadY = std::round(solution.fullBleed ? (10.0f * dp) : (12.0f * scale));
    float const lineGap  = std::round(5.0f * scale);
    float const titleH   = std::ceil(baseFont * kFontScaleCardTitle);
    float const metaH    = std::ceil(baseFont * kFontScaleMeta);
    float const footerH  = footPadY * 2.0f + titleH + lineGap + metaH;
    float const cardH    = thumbH + footerH;

    auto const& ui       = vm.uiState();
    int const   rowCount = static_cast<int>(
        (ui.visibleIndices.size() + static_cast<std::size_t>(columns) - 1) / static_cast<std::size_t>(columns)
    );
    float const rowStride = cardH + gap;

    ImGui::SetCursorPos({padX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {gap, gap});

    auto const&      items = ui.replays();
    ImGuiListClipper clipper;
    clipper.Begin(rowCount, rowStride);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            ImGui::SetCursorPosX(padX);
            for (int col = 0; col < columns; ++col) {
                std::size_t const visibleIdx = static_cast<std::size_t>(row * columns + col);
                if (visibleIdx >= ui.visibleIndices.size()) break;
                if (col > 0) ImGui::SameLine(0.0f, gap);
                drawCard(
                    vm,
                    items[ui.visibleIndices[visibleIdx]],
                    visibleIdx,
                    cardW,
                    solution,
                    dm,
                    uiMetrics,
                    overlayActive
                );
            }
        }
    }
    ImGui::Dummy({0.0f, padY});
    ImGui::PopStyleVar();
}

void SelectReplayScreen::drawCard(
    browser::ReplayBrowserViewModel&           vm,
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width,
    core::ui::ListLayoutSolution const&        solution,
    core::ui::DisplayMetrics const&            dm,
    core::ui::UiMetrics const&                 uiMetrics,
    bool                                       overlayActive
) {
    float const scale     = uiScaleFor(uiMetrics);
    float const dp        = dm.effectiveDpi();
    bool const  selected  = vm.uiState().isSelected(replay.replayId);
    bool const  touchLike = uiMetrics.isTouch() || solution.fullBleed;
    float const rounding  = std::round(theme::kCardRounding * scale);
    float const baseFont  = ImGui::GetFontSize();
    float const thumbH    = std::round(width * 9.0f / 16.0f);
    float const footPadX  = std::round(solution.fullBleed ? (12.0f * dp) : (14.0f * scale));
    float const footPadY  = std::round(solution.fullBleed ? (10.0f * dp) : (12.0f * scale));
    float const lineGap   = std::round(5.0f * scale);
    float const titleH    = std::ceil(baseFont * kFontScaleCardTitle);
    float const metaH     = std::ceil(baseFont * kFontScaleMeta);
    float const footerH   = footPadY * 2.0f + titleH + lineGap + metaH;
    float const height    = thumbH + footerH;

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmt = mAnimator.animate("card-sel", replay.replayId, selected ? 1.0f : 0.0f, true);

    // Draw soft outer accent glow in the parent scroll draw list so it is never clipped by the card child.
    if (selectedAmt > 0.01f) {
        ImVec2 const      outerMin = ImGui::GetCursorScreenPos();
        ImVec2 const      outerMax{outerMin.x + width, outerMin.y + height};
        ImDrawList* const parentDraw = ImGui::GetWindowDrawList();
        int const         glowAlpha  = static_cast<int>(std::lround(selectedAmt * 46.0f)); // ~0.18
        parentDraw->AddRect(
            {outerMin.x - 1.5f, outerMin.y - 1.5f},
            {outerMax.x + 1.5f, outerMax.y + 1.5f},
            theme::withAlpha(theme::kAccent, glowAlpha),
            rounding + 1.5f,
            0,
            3.0f
        );
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##card",
        {width, height},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const cardMin = ImGui::GetWindowPos();
    ImVec2 const cardMax{cardMin.x + width, cardMin.y + height};
    bool const   cardHovered = !overlayActive && ImGui::IsMouseHoveringRect(cardMin, cardMax)
                          && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    float const hoverAmt = mAnimator.animate("card-hov", replay.replayId, cardHovered ? 1.0f : 0.0f, true);

    ImDrawList* const draw     = ImGui::GetWindowDrawList();
    ImU32 const       baseFill = playback::editor::ui::lerpColor(kSurfaceCard, kSurfaceCardHover, hoverAmt);
    ImU32 const       cardFill = playback::editor::ui::lerpColor(baseFill, kSurfaceCardSelected, selectedAmt);
    draw->AddRectFilled(cardMin, cardMax, cardFill, rounding);

    // Flush edge-to-edge 16:9 top thumbnail clipped cleanly to top card corners.
    ImGui::SetCursorPos({0.0f, 0.0f});
    ImVec2 const thumbMin = ImGui::GetCursorScreenPos();
    ImVec2 const thumbMax{thumbMin.x + width, thumbMin.y + thumbH};
    drawPreview(replay, {width, thumbH}, rounding, ImDrawFlags_RoundCornersTop, dp);

    // Gentle bottom scrim over bottom 32% of thumbnail only.
    float const gradH = std::round(thumbH * 0.32f);
    draw->AddRectFilledMultiColor(
        {thumbMin.x, thumbMax.y - gradH},
        thumbMax,
        IM_COL32(0x0b, 0x0d, 0x12, 0x00),
        IM_COL32(0x0b, 0x0d, 0x12, 0x00),
        IM_COL32(0x0b, 0x0d, 0x12, 0x9e),
        IM_COL32(0x0b, 0x0d, 0x12, 0x9e)
    );

    // Two quiet frosted dark-glass micro-pills: top-right status dot-pill & bottom-right duration.
    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const inset      = std::round(7.0f * scale);
    float const statusPadX = std::round(7.0f * scale);
    float const statusPadY = std::round(2.5f * scale);
    float const dotDiam    = std::max(5.0f, std::round(5.0f * scale));
    float const dotGap     = std::round(5.0f * scale);

    auto const   status   = replayStatusInfo(replay);
    float const  maxPillW = std::max(40.0f, width - inset * 2.0f);
    ImVec2 const statusSz = measureDotPill(status.pillLabel, statusPadX, statusPadY, dotDiam, dotGap);
    float const  pillW    = std::min(statusSz.x, maxPillW);
    drawDotPill(
        draw,
        {thumbMax.x - inset - pillW, thumbMin.y + inset},
        status.dotColor,
        status.pillLabel,
        kGlassStatusBg,
        kGlassStatusBorder,
        theme::kText,
        statusPadX,
        statusPadY,
        dotDiam,
        dotGap,
        pillW
    );

    std::string const durationText = formatDurationCompact(replay);
    float const       durPadX      = std::round(6.0f * scale);
    float const       durPadY      = std::round(2.0f * scale);
    float const       durR         = std::round(5.0f * scale);
    ImVec2 const      durSz        = measureCornerPill(durationText, durPadX, durPadY);
    drawCornerPill(
        draw,
        {thumbMax.x - inset - durSz.x, thumbMax.y - inset - durSz.y},
        durationText,
        kGlassDurationBg,
        kGlassDurationBorder,
        kGlassDurationText,
        durPadX,
        durPadY,
        durR
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Pointer hover-only play affordance centered on thumbnail (never permanently stamped when selected).
    float const  playVis = (replay.canOpen && !touchLike)
                             ? mAnimator.animate("card-play", replay.replayId, cardHovered ? 1.0f : 0.0f, true)
                             : 0.0f;
    ImVec2 const playCenter{(thumbMin.x + thumbMax.x) * 0.5f, (thumbMin.y + thumbMax.y) * 0.5f};
    float const  playRadius = std::clamp(thumbH * 0.17f, 15.0f * scale, 21.0f * scale);

    // Full-card hit area with overlap allowed so foreground overflow button takes priority cleanly.
    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##card-hit", {width, height});
    bool const cardDoubleClicked = !overlayActive && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                                && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && ImGui::IsItemHovered();
    bool const cardLeftClicked  = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Left);
    bool const cardRightClicked = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Right);

    if (cardRightClicked && !touchLike) {
        cancelPendingDetailOpen();
        if (!selected || vm.uiState().selectedIds.size() != 1) {
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
        }
    }
    if (!touchLike) {
        drawItemContextMenu(vm, "##card-ctx", replay, solution.safeRect);
    }

    if (playVis > 0.01f) {
        bool const playHovered = !overlayActive
                              && ImGui::IsMouseHoveringRect(
                                  {playCenter.x - playRadius, playCenter.y - playRadius},
                                  {playCenter.x + playRadius, playCenter.y + playRadius}
                              );
        drawPlayCircleOverlay(draw, playCenter, playRadius, playVis, playHovered);
    }

    // Quiet borderless circular [⋮] icon button aligned with the title row (touch expands invisible hit rect only).
    float const footerTop     = thumbH;
    float const contentLocalY = footerTop + std::floor((footerH - (titleH + lineGap + metaH)) * 0.5f);
    float const moreVisSize   = std::round(28.0f * scale);
    float const moreCenterX   = width - footPadX - moreVisSize * 0.5f + std::round(2.0f * scale);
    float const moreCenterY   = contentLocalY + titleH * 0.5f;

    ImGui::SetCursorPos({moreCenterX - moreVisSize * 0.5f, moreCenterY - moreVisSize * 0.5f});
    bool const moreClicked = playback::ui::iconButton(
        "##card-more",
        ICON_MORE,
        playback::ui::ButtonProps{
            .variant          = playback::ui::ButtonVariant::Ghost,
            .shape            = core::ui::ShapeRole::Circle,
            .enabled          = !overlayActive,
            .explicitWidthPx  = moreVisSize,
            .explicitHeightPx = moreVisSize,
            .hitClipBounds    = core::ui::RectF{cardMin.x, cardMin.y, width, height},
    }
    );
    bool const moreHovered = !overlayActive && ImGui::IsItemHovered();
    struct {
        bool clicked;
        bool hovered;
    } const moreBtn{moreClicked, moreHovered};
    float const titleRightLimit = cardMin.x + (moreCenterX - moreVisSize * 0.5f) - std::round(4.0f * scale);
    float const metaRightLimit  = cardMax.x - footPadX;

    // Footer text: single-line crisp title + deduplicated muted metadata row.
    float const textX    = cardMin.x + footPadX;
    float const contentY = cardMin.y + contentLocalY;

    std::string const displayName = replay.displayName();
    ImGui::SetWindowFontScale(kFontScaleCardTitle);
    drawEllipsizedText(displayName, {textX, contentY}, titleRightLimit, theme::kText);

    std::string const compactDate = formatModifiedTime(replay.lastModified, true);
    std::string const sizeStr     = formatSize(replay.fileSize);
    std::string       metaLine;
    if (hasDistinctWorldName(replay)) {
        metaLine = std::string(trimView(replay.worldName)) + " · " + sizeStr + " · " + compactDate;
    } else {
        metaLine = sizeStr + " · " + compactDate;
    }

    ImGui::SetWindowFontScale(kFontScaleMeta);
    drawEllipsizedText(metaLine, {textX, contentY + titleH + lineGap}, metaRightLimit, theme::kTextDim);
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Resolve card click priority without double firing.
    if (moreBtn.clicked) {
        cancelPendingDetailOpen();
        if (touchLike || solution.showExplicitCardOverflow) {
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
        } else {
            if (!selected || vm.uiState().selectedIds.size() != 1) {
                vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            }
            ImGui::OpenPopup("##card-ctx");
        }
    } else if (!moreBtn.hovered && cardDoubleClicked && !touchLike) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
        vm.dispatch(browser::actions::OpenSelected{});
    } else if (!moreBtn.hovered && cardLeftClicked) {
        if (touchLike) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
        } else {
            auto const& io = ImGui::GetIO();
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, io.KeyCtrl, io.KeyShift});
            if (!io.KeyCtrl && !io.KeyShift) {
                armPendingDetailOpen(replay.replayId);
            } else {
                cancelPendingDetailOpen();
            }
        }
    }

    // Clipped top sheen + hairline resting/hover rim or crisp 1.5px accent focus ring.
    if (selectedAmt < 0.99f) {
        int const sheenAlpha = static_cast<int>(std::lround((1.0f - selectedAmt * 0.7f) * 18.0f));
        drawTopHighlight(draw, cardMin, cardMax, rounding, IM_COL32(0xff, 0xff, 0xff, sheenAlpha));
    }
    ImU32 const borderCol = playback::editor::ui::lerpColor(
        playback::editor::ui::lerpColor(theme::kBorderSubtle, kSurfaceCardRimHover, hoverAmt),
        theme::kAccent,
        selectedAmt
    );
    float const borderThick = 1.0f + selectedAmt * 0.5f;
    draw->AddRect(
        {cardMin.x + 0.5f, cardMin.y + 0.5f},
        {cardMax.x - 0.5f, cardMax.y - 0.5f},
        borderCol,
        rounding,
        0,
        borderThick
    );

    ImGui::EndChild();
    ImGui::PopID();
}

void SelectReplayScreen::drawList(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics,
    bool                                overlayActive
) {
    float const scale = uiScaleFor(uiMetrics);
    float const dp    = dm.effectiveDpi();
    float const padX  = solution.horizontalMarginPx;
    float const padY  = std::round(10.0f * scale);
    float const rowH =
        uiMetrics.isTouch() ? std::max(64.0f * dp, std::round(64.0f * scale)) : std::round(58.0f * scale);
    float const rowW       = std::max(120.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);
    auto const  cols       = computeListColumns(rowW, scale);
    bool const  showHeader = rowW >= 520.0f * scale;

    ImGui::SetCursorPos({padX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});

    // Subtle table column header strip on Medium / Expanded / Studio.
    if (showHeader) {
        float const  headerH = std::round(26.0f * scale);
        ImVec2 const hMin    = ImGui::GetCursorScreenPos();
        ImVec2 const hMax{hMin.x + rowW, hMin.y + headerH};
        ImGui::Dummy({rowW, headerH});

        ImDrawList* const draw = ImGui::GetWindowDrawList();
        ImGui::SetWindowFontScale(kFontScaleTableHeader);
        float const textY = hMin.y + (headerH - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY();

        drawEllipsizedText(
            "playback.replayBrowser.field.name"_tr(),
            {hMin.x + cols.nameX, textY},
            hMin.x + cols.nameX + cols.nameW,
            theme::kTextDim
        );
        if (cols.showDuration) {
            drawEllipsizedText(
                "playback.replayBrowser.field.duration"_tr(),
                {hMin.x + cols.durationX, textY},
                hMin.x + cols.durationX + cols.durationW,
                theme::kTextDim
            );
        }
        if (cols.showSize) {
            drawEllipsizedText(
                "playback.replayBrowser.field.size"_tr(),
                {hMin.x + cols.sizeX, textY},
                hMin.x + cols.sizeX + cols.sizeW,
                theme::kTextDim
            );
        }
        if (cols.showVersion) {
            drawEllipsizedText(
                "playback.replayBrowser.compat.versionLabel"_tr(),
                {hMin.x + cols.versionX, textY},
                hMin.x + cols.versionX + cols.versionW,
                theme::kTextDim
            );
        }
        if (cols.showModified) {
            drawEllipsizedText(
                "playback.replayBrowser.field.modified"_tr(),
                {hMin.x + cols.modifiedX, textY},
                hMin.x + cols.modifiedX + cols.modifiedW,
                theme::kTextDim
            );
        }
        ImGui::SetWindowFontScale(kFontScaleBody);
        draw->AddLine({hMin.x, hMax.y - 1.0f}, {hMax.x, hMax.y - 1.0f}, theme::kBorderSubtle, 1.0f);
    }

    auto const&      ui    = vm.uiState();
    auto const&      items = ui.replays();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(ui.visibleIndices.size()), rowH);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            auto const visibleIdx = static_cast<std::size_t>(i);
            ImGui::SetCursorPosX(padX);
            drawListRow(
                vm,
                items[ui.visibleIndices[visibleIdx]],
                visibleIdx,
                rowW,
                rowH,
                solution,
                dm,
                uiMetrics,
                overlayActive
            );
        }
    }
    ImGui::Dummy({0.0f, padY});
    ImGui::PopStyleVar();
}

void SelectReplayScreen::drawListRow(
    browser::ReplayBrowserViewModel&           vm,
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width,
    float                                      rowHeight,
    core::ui::ListLayoutSolution const&        solution,
    core::ui::DisplayMetrics const&            dm,
    core::ui::UiMetrics const&                 uiMetrics,
    bool                                       overlayActive
) {
    float const scale     = uiScaleFor(uiMetrics);
    float const dp        = dm.effectiveDpi();
    bool const  selected  = vm.uiState().isSelected(replay.replayId);
    bool const  touchLike = uiMetrics.isTouch() || solution.fullBleed;
    float const rounding  = std::round(6.0f * scale);
    auto const  cols      = computeListColumns(width, scale);

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmt = mAnimator.animate("row-sel", replay.replayId, selected ? 1.0f : 0.0f, true);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##list-row",
        {width, rowHeight},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const rMin = ImGui::GetWindowPos();
    ImVec2 const rMax{rMin.x + width, rMin.y + rowHeight};
    bool const   hovered = !overlayActive && ImGui::IsMouseHoveringRect(rMin, rMax)
                      && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    float const hoverAmt = mAnimator.animate("row-hov", replay.replayId, hovered ? 1.0f : 0.0f, true);

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    // Clean flat highlight: soft hover wash or translucent accent selection wash + 3dp left accent bar.
    if (selectedAmt > 0.01f || hoverAmt > 0.01f) {
        ImU32 const hoverFill = theme::withAlpha(kRowHoverFill, static_cast<int>(std::lround(hoverAmt * 11.0f)));
        ImU32 const selFill   = theme::withAlpha(kRowSelectedFill, static_cast<int>(std::lround(selectedAmt * 31.0f)));
        ImU32 const rowFill =
            selectedAmt > 0.01f ? playback::editor::ui::lerpColor(hoverFill, selFill, selectedAmt) : hoverFill;
        draw->AddRectFilled({rMin.x, rMin.y + 1.0f}, {rMax.x, rMax.y - 1.0f}, rowFill, rounding);
    }
    if (selectedAmt > 0.01f) {
        float const barW     = std::max(3.0f, std::round(3.0f * scale));
        float const barInset = std::round(8.0f * scale);
        draw->AddRectFilled(
            {rMin.x, rMin.y + barInset},
            {rMin.x + barW, rMax.y - barInset},
            theme::withAlpha(theme::kAccent, static_cast<int>(std::lround(selectedAmt * 255.0f))),
            barW * 0.5f
        );
    }

    // Left 72x40dp rounded 16:9 thumbnail.
    float const thumbY = std::floor((rowHeight - cols.thumbH) * 0.5f);
    ImGui::SetCursorPos({cols.thumbX, thumbY});
    drawPreview(replay, {cols.thumbW, cols.thumbH}, std::round(5.0f * scale), ImDrawFlags_RoundCornersAll, dp);

    // Full-row interactive hit area with overlap allowed for trailing [⋮] icon button.
    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##row-hit", {width, rowHeight});
    bool const dblClick = !overlayActive && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                       && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && ImGui::IsItemHovered();
    bool const lClick = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Left);
    bool const rClick = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Right);

    if (rClick) {
        cancelPendingDetailOpen();
        if (!selected || vm.uiState().selectedIds.size() != 1) {
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
        }
    }
    drawItemContextMenu(vm, "##row-ctx", replay, solution.safeRect);

    // Trailing quiet borderless [⋮] button.
    ImGui::SetCursorPos({cols.moreCenterX - cols.moreVisualSize * 0.5f, (rowHeight - cols.moreVisualSize) * 0.5f});
    bool const moreClicked = playback::ui::iconButton(
        "##row-more",
        ICON_MORE,
        playback::ui::ButtonProps{
            .variant          = playback::ui::ButtonVariant::Ghost,
            .shape            = core::ui::ShapeRole::Circle,
            .enabled          = !overlayActive,
            .explicitWidthPx  = cols.moreVisualSize,
            .explicitHeightPx = cols.moreVisualSize,
            .hitClipBounds    = core::ui::RectF{rMin.x, rMin.y, width, rowHeight},
    }
    );
    bool const moreHovered = !overlayActive && ImGui::IsItemHovered();
    struct {
        bool clicked;
        bool hovered;
    } const moreBtn{moreClicked, moreHovered};

    if (moreBtn.clicked) {
        cancelPendingDetailOpen();
        if (touchLike || solution.showExplicitCardOverflow) {
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
        } else {
            if (!selected || vm.uiState().selectedIds.size() != 1) {
                vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            }
            ImGui::OpenPopup("##row-ctx");
        }
    } else if (!moreBtn.hovered && dblClick && !touchLike) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
        vm.dispatch(browser::actions::OpenSelected{});
    } else if (!moreBtn.hovered && lClick) {
        if (touchLike) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, false, false});
            vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
        } else {
            auto const& io = ImGui::GetIO();
            vm.dispatch(browser::actions::SelectItem{replay.replayId, visibleIndex, io.KeyCtrl, io.KeyShift});
            if (!io.KeyCtrl && !io.KeyShift) {
                armPendingDetailOpen(replay.replayId);
            } else {
                cancelPendingDetailOpen();
            }
        }
    }

    // Name column: crisp title + deduplicated muted world subtitle (vertically centered when single-line).
    float const nameLeft  = rMin.x + cols.nameX;
    float const nameRight = nameLeft + cols.nameW;
    bool const  showWorld = hasDistinctWorldName(replay);
    float const baseFont  = ImGui::GetFontSize();
    if (showWorld) {
        float const titleH   = std::ceil(baseFont * kFontScaleBody);
        float const subH     = std::ceil(baseFont * kFontScaleMeta);
        float const gapY     = std::round(3.0f * scale);
        float const blockTop = rMin.y + std::floor((rowHeight - (titleH + gapY + subH)) * 0.5f);
        ImGui::SetWindowFontScale(kFontScaleBody);
        drawEllipsizedText(replay.displayName(), {nameLeft, blockTop + textOpticalOffsetY()}, nameRight, theme::kText);
        ImGui::SetWindowFontScale(kFontScaleMeta);
        drawEllipsizedText(
            trimView(replay.worldName),
            {nameLeft, blockTop + titleH + gapY + textOpticalOffsetY()},
            nameRight,
            theme::kTextDim
        );
    } else {
        ImGui::SetWindowFontScale(kFontScaleBody);
        float const titleY = rMin.y + (rowHeight - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY();
        drawEllipsizedText(replay.displayName(), {nameLeft, titleY}, nameRight, theme::kText);
    }

    // Fixed aligned right columns.
    ImGui::SetWindowFontScale(kFontScaleMeta);
    float const metaCenterY = rMin.y + (rowHeight - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY();

    if (cols.showDuration) {
        drawEllipsizedText(
            formatDurationCompact(replay),
            {rMin.x + cols.durationX, metaCenterY},
            rMin.x + cols.durationX + cols.durationW,
            theme::kTextSecondary
        );
    }
    if (cols.showSize) {
        drawEllipsizedText(
            formatSize(replay.fileSize),
            {rMin.x + cols.sizeX, metaCenterY},
            rMin.x + cols.sizeX + cols.sizeW,
            theme::kTextDim
        );
    }
    if (cols.showVersion) {
        ImGui::SetWindowFontScale(kFontScaleBadge);
        auto const   status  = replayStatusInfo(replay);
        float const  pPadX   = std::round(7.0f * scale);
        float const  pPadY   = std::round(2.5f * scale);
        float const  dotDiam = std::max(5.0f, std::round(5.0f * scale));
        float const  dotGap  = std::round(5.0f * scale);
        ImVec2 const pillSz  = measureDotPill(status.pillLabel, pPadX, pPadY, dotDiam, dotGap);
        float const  pillY   = rMin.y + std::floor((rowHeight - pillSz.y) * 0.5f);
        drawDotPill(
            draw,
            {rMin.x + cols.versionX, pillY},
            status.dotColor,
            status.pillLabel,
            IM_COL32(0xff, 0xff, 0xff, 0x0b),
            theme::kBorderSubtle,
            theme::kTextSecondary,
            pPadX,
            pPadY,
            dotDiam,
            dotGap,
            cols.versionW
        );
        ImGui::SetWindowFontScale(kFontScaleMeta);
    }
    if (cols.showModified) {
        bool const useCompactDate = cols.modifiedW < std::round(116.0f * scale);
        drawEllipsizedText(
            formatModifiedTime(replay.lastModified, useCompactDate),
            {rMin.x + cols.modifiedX, metaCenterY},
            rMin.x + cols.modifiedX + cols.modifiedW,
            theme::kTextDim
        );
    }
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Subtle bottom hairline faded out during hover/selection so rounded row highlights feel seamless.
    float const dividerFade = 1.0f - std::max(hoverAmt, selectedAmt);
    if (dividerFade > 0.05f) {
        draw->AddLine(
            {rMin.x + cols.padX, rMax.y - 1.0f},
            {rMax.x - cols.padX, rMax.y - 1.0f},
            theme::withAlpha(kRowHairline, static_cast<int>(std::lround(dividerFade * 12.0f))),
            1.0f
        );
    }

    ImGui::EndChild();
    ImGui::PopID();
}

void SelectReplayScreen::drawItemContextMenu(
    browser::ReplayBrowserViewModel&           vm,
    char const*                                popupId,
    playback::state::ReplayBrowserEntry const& replay,
    core::ui::RectF const&
) {
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::kSurfaceRaised);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    float const unit = playback::ui::ctx().theme.unit();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(12.0f * unit), std::round(10.0f * unit)});
    bool const open = ImGui::BeginPopupContextItem(popupId);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!open) return;

    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {std::round(10.0f * unit), std::round(10.0f * unit)});
    ImGui::BeginDisabled(!replay.canOpen);
    if (ImGui::MenuItem("playback.replayBrowser.action.openEditor"_tr().c_str())) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenSelected{});
    }
    ImGui::EndDisabled();
    if (ImGui::MenuItem("playback.replayBrowser.action.viewDetails"_tr().c_str())) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::SetDetailDrawerOpen{true});
    }
    ImGui::BeginDisabled(!replay.canOpen);
    if (ImGui::MenuItem("playback.replayBrowser.action.rename"_tr().c_str())) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenRenameDialog{});
    }
    ImGui::EndDisabled();
    ImGui::Separator();
    if (ImGui::MenuItem("playback.replayBrowser.action.copyPath"_tr().c_str())) {
        ImGui::SetClipboardText(core::util::pathToUtf8(replay.path).c_str());
    }
    if (playback::ui::traits().supportsRevealPath
        && ImGui::MenuItem("playback.replayBrowser.action.showInFolder"_tr().c_str())) {
        vm.dispatch(browser::actions::ShowInFolder{replay.path});
    }
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDangerText);
    if (ImGui::MenuItem("playback.replayBrowser.action.delete"_tr().c_str())) {
        cancelPendingDetailOpen();
        vm.dispatch(browser::actions::OpenDeleteDialog{});
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

void SelectReplayScreen::drawDetailSurface(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics
) {
    using playback::core::ui::SurfacePresentation;
    if (solution.detailPresentation == SurfacePresentation::Hidden || solution.detailRect.empty()) return;

    bool const  isModal       = solution.detailPresentation == SurfacePresentation::ModalDialog;
    bool const  isBottomSheet = solution.detailPresentation == SurfacePresentation::BottomSheet;
    bool const  isDocked      = solution.detailPresentation == SurfacePresentation::DockedPane;
    bool const  isSideSheet   = solution.detailPresentation == SurfacePresentation::SideSheet;
    bool const  isCompact     = solution.fullBleed || isSideSheet || isBottomSheet;
    bool const  isOverlay     = !isDocked;
    bool const  hasFullScrim  = isModal || isBottomSheet;
    float const scale         = uiScaleFor(uiMetrics);
    float const dp            = dm.effectiveDpi();
    float const unit          = isCompact ? dp : scale;
    float const modalR        = std::round(12.0f * unit);
    float const sheetXlR      = core::ui::resolveShapeRadius(core::ui::ShapeRole::Xl, solution.detailRect.h, dp);

    if (hasFullScrim) {
        // Zero-overlap full-screen scrim hosting 4 non-overlapping dismiss strips + the detail surface child.
        ImVec2 const dispSize = ImGui::GetIO().DisplaySize;
        float const  dispW    = std::max(0.0f, dispSize.x);
        float const  dispH    = std::max(0.0f, dispSize.y);

        ImGui::SetCursorPos({0.0f, 0.0f});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kSurfaceModalScrim);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::BeginChild(
            "##rb-modal-overlay",
            dispSize,
            false,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus
        );
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const detailLeft  = std::clamp(solution.detailRect.x, 0.0f, dispW);
        float const detailTop   = std::clamp(solution.detailRect.y, 0.0f, dispH);
        float const detailRight = std::clamp(solution.detailRect.right(), detailLeft, dispW);
        float const detailBot   = std::clamp(solution.detailRect.bottom(), detailTop, dispH);
        float const detailH     = detailBot - detailTop;

        auto drawDismissStrip = [&](char const* id, ImVec2 pos, ImVec2 size) {
            if (size.x <= 0.0f || size.y <= 0.0f) return;
            ImGui::SetCursorPos(pos);
            if (ImGui::InvisibleButton(id, size)) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::SetDetailDrawerOpen{false});
            }
        };
        drawDismissStrip("##rb-scrim-top", {0.0f, 0.0f}, {dispW, detailTop});
        drawDismissStrip("##rb-scrim-bottom", {0.0f, detailBot}, {dispW, dispH - detailBot});
        drawDismissStrip("##rb-scrim-left", {0.0f, detailTop}, {detailLeft, detailH});
        drawDismissStrip("##rb-scrim-right", {detailRight, detailTop}, {dispW - detailRight, detailH});

        // Refined multi-pass ambient drop shadow cast by the detail surface onto the scrim.
        ImDrawList* const overlayDraw = ImGui::GetWindowDrawList();
        ImVec2 const      ovOrigin    = ImGui::GetWindowPos();
        ImVec2 const      mMin{ovOrigin.x + solution.detailRect.x, ovOrigin.y + solution.detailRect.y};
        ImVec2 const      mMax{mMin.x + solution.detailRect.w, mMin.y + solution.detailRect.h};
        float const       shadowR     = isBottomSheet ? sheetXlR : modalR;
        ImDrawFlags const shadowFlags = isBottomSheet ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersAll;
        struct ModalShadowPass {
            float spread;
            float offsetY;
            int   alpha;
        };
        constexpr std::array<ModalShadowPass, 4> shadowPasses{
            {
             {4.0f, 2.0f, 0x30},
             {10.0f, 5.0f, 0x20},
             {18.0f, 8.0f, 0x12},
             {28.0f, 12.0f, 0x08},
             }
        };
        for (auto const& pass : shadowPasses) {
            float const s  = std::round(pass.spread * unit);
            float const oy = std::round(pass.offsetY * unit);
            overlayDraw->AddRectFilled(
                {mMin.x - s, mMin.y - s * 0.5f + oy},
                {mMax.x + s, mMax.y + s + oy},
                IM_COL32(0x00, 0x00, 0x00, pass.alpha),
                shadowR + s * 0.65f,
                shadowFlags
            );
        }
    } else if (isOverlay) {
        // Fallback scrim for non-modal overlay presentations.
        float const scrimW = std::max(0.0f, solution.detailRect.x - solution.gridRect.x);
        if (scrimW > 0.0f && solution.gridRect.h > 0.0f) {
            ImGui::SetCursorPos({solution.gridRect.x, solution.gridRect.y});
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kSurfaceScrim);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
            ImGui::BeginChild(
                "##rb-detail-scrim",
                {scrimW, solution.gridRect.h},
                false,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
            );
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if (ImGui::InvisibleButton("##rb-scrim-dismiss", {scrimW, solution.gridRect.h})) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::SetDetailDrawerOpen{false});
            }
            ImGui::EndChild();
        }
    }

    ImGui::SetCursorPos({solution.detailRect.x, solution.detailRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##rb-detail-surface",
        {solution.detailRect.w, solution.detailRect.h},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const      pMin = ImGui::GetWindowPos();
    ImVec2 const      pMax{pMin.x + solution.detailRect.w, pMin.y + solution.detailRect.h};
    ImDrawList* const draw = ImGui::GetWindowDrawList();

    if (isModal) {
        draw->AddRectFilled(pMin, pMax, kSurfaceModalSheet, modalR);
        drawTopHighlight(draw, pMin, pMax, modalR, theme::kTopHighlight);
        draw->AddRect({pMin.x + 0.5f, pMin.y + 0.5f}, {pMax.x - 0.5f, pMax.y - 0.5f}, theme::kBorder, modalR, 0, 1.0f);
    } else if (isBottomSheet) {
        draw->AddRectFilled(pMin, pMax, kSurfaceOverlaySheet, sheetXlR, ImDrawFlags_RoundCornersTop);
        draw->AddRect(
            {pMin.x + 0.5f, pMin.y + 0.5f},
            {pMax.x - 0.5f, pMax.y},
            theme::kBorder,
            sheetXlR,
            ImDrawFlags_RoundCornersTop,
            1.0f
        );
        // M3 centered 36x4dp drag handle pill at top of sheet.
        float const handleW = std::round(36.0f * dp);
        float const handleH = std::round(4.0f * dp);
        float const handleX = pMin.x + (solution.detailRect.w - handleW) * 0.5f;
        float const handleY = pMin.y + std::round(8.0f * dp);
        draw->AddRectFilled(
            {handleX, handleY},
            {handleX + handleW, handleY + handleH},
            IM_COL32(0xff, 0xff, 0xff, 0x40),
            handleH * 0.5f
        );
    } else if (isSideSheet) {
        draw->AddRectFilled(pMin, pMax, kSurfaceOverlaySheet, modalR, ImDrawFlags_RoundCornersLeft);
        draw->AddRect(pMin, pMax, theme::kBorder, modalR, ImDrawFlags_RoundCornersLeft, 1.0f);
    } else if (isOverlay) {
        draw->AddRectFilled(pMin, pMax, kSurfaceOverlaySheet);
        draw->AddLine(pMin, {pMin.x, pMax.y}, theme::kBorder, 1.0f);
    } else {
        draw->AddRectFilled(pMin, pMax, theme::kSurfaceBase);
        draw->AddLine(pMin, {pMin.x, pMax.y}, theme::kBorderSubtle, 1.0f);
    }

    // Header row and inline rename live in drawDetailContent so the single-layer modal switches cleanly in place.
    float const handleAreaH = isBottomSheet ? std::round(16.0f * dp) : 0.0f;
    float const bodyH       = std::max(0.0f, solution.detailRect.h - handleAreaH);
    ImGui::SetCursorPos({0.0f, handleAreaH});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##rb-detail-body",
        {solution.detailRect.w, bodyH},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    drawDetailContent(vm, solution, dm, uiMetrics, isCompact);

    ImGui::EndChild();
    ImGui::EndChild();
    if (hasFullScrim) {
        ImGui::EndChild();
    }
}

void SelectReplayScreen::drawDetailContent(
    browser::ReplayBrowserViewModel&    vm,
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiMetrics const&          uiMetrics,
    bool                                isCompact
) {
    float const scale   = uiScaleFor(uiMetrics);
    float const dp      = dm.effectiveDpi();
    float const unit    = isCompact ? dp : scale;
    float const rootW   = ImGui::GetWindowWidth();
    float const rootH   = ImGui::GetWindowHeight();
    float const padX    = std::round(isCompact ? (16.0f * dp) : (24.0f * scale));
    float const padY    = std::round(isCompact ? (14.0f * dp) : (20.0f * scale));
    float const innerW  = std::max(1.0f, rootW - padX * 2.0f);
    float const iconGap = std::round(6.0f * unit);
    auto const& ui      = vm.uiState();

    auto const singleSelHeader = ui.selectedReplay();
    bool const isOverlay       = solution.detailPresentation != core::ui::SurfacePresentation::DockedPane;
    bool const inlineRename =
        ui.detailDrawerOpen && ui.renameDialogOpen && singleSelHeader && (*singleSelHeader)->canOpen;
    bool const justEnteredRename = inlineRename && !mWasInlineRenameOpen;
    mWasInlineRenameOpen         = inlineRename;

    std::string const renameErrorKey = inlineRename ? vm.renameInlineError() : std::string{};
    std::string const renameErrorTxt = formatRenameInlineError(renameErrorKey);
    std::string const normalizedName =
        inlineRename ? browser::ReplayBrowserViewModel::normalizeReplayBaseName(ui.renameBuffer) : std::string{};

    float const headerH = std::round(48.0f * unit);
    float const errLineH =
        (!renameErrorTxt.empty()) ? (std::ceil(ImGui::GetFontSize() * kFontScaleMeta) + std::round(6.0f * unit)) : 0.0f;
    float             headerTotalH = headerH + errLineH;
    ImVec2 const      hdrOrigin    = ImGui::GetWindowPos();
    ImDrawList* const hdrDraw      = ImGui::GetWindowDrawList();

    if (inlineRename) {
        std::string const cancelLabel = "playback.replayBrowser.dialog.cancel"_tr();
        std::string const saveLabel   = "playback.replayBrowser.dialog.rename.save"_tr();
        float const       ctrlH =
            isCompact ? std::max(std::round(38.0f * dp), uiMetrics.controlHeightPx * 0.85f) : std::round(34.0f * scale);
        float const ctrlY   = std::floor((headerH - ctrlH) * 0.5f);
        float const ctrlGap = std::round(10.0f * unit);
        float const btnPadX = std::clamp(
            (innerW - ctrlGap - textWidth(saveLabel) - textWidth(cancelLabel)) * 0.25f,
            0.0f,
            std::round(16.0f * unit)
        );
        float const saveW   = std::max(std::round(56.0f * unit), textWidth(saveLabel) + btnPadX * 2.0f);
        float const cancelW = std::max(std::round(56.0f * unit), textWidth(cancelLabel) + btnPadX * 2.0f);

        constexpr std::string_view kExtText = ".playback";
        ImGui::SetWindowFontScale(kFontScaleMeta);
        float const extPadX = std::round(8.0f * unit);
        float const extGap  = std::round(4.0f * unit);
        float const extW    = std::ceil(iconLabelWidth(ICON_LOCK, kExtText, extGap) + extPadX * 2.0f);
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const buttonsW  = cancelW + ctrlGap + saveW;
        bool const  wrap      = innerW < std::round(80.0f * unit) + extW + ctrlGap * 2.0f + buttonsW;
        float const inputW    = std::max(1.0f, innerW - extW - ctrlGap - (wrap ? 0.0f : buttonsW + ctrlGap));
        float const buttonY   = ctrlY + (wrap ? ctrlH + ctrlGap : 0.0f);
        headerTotalH         += buttonY - ctrlY;
        float const inputX    = padX;

        std::array<char, 256> buffer{};
        std::copy_n(ui.renameBuffer.data(), std::min(ui.renameBuffer.size(), buffer.size() - 1), buffer.data());

        ImGui::SetCursorPos({inputX, ctrlY});
        ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::kInputBg);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, theme::kInputBgHover);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, theme::kInputBgActive);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
        if (!renameErrorTxt.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonDangerBorder);
        }
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, std::round(6.0f * unit));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        float const framePadY = std::max(2.0f, std::floor((ctrlH - ImGui::GetFontSize()) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {std::round(8.0f * unit), framePadY});
        if (justEnteredRename) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(inputW);
        bool const enterPressed = ImGui::InputText(
            "##rb-inline-rename-input",
            buffer.data(),
            buffer.size(),
            ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue
        );
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(!renameErrorTxt.empty() ? 5 : 4);

        std::string const updatedText(buffer.data());
        if (updatedText != ui.renameBuffer) {
            vm.dispatch(browser::actions::SetRenameBuffer{updatedText});
        }

        if (enterPressed && vm.renameInlineError().empty()) {
            vm.dispatch(browser::actions::ConfirmRename{});
        }

        // Locked .playback suffix capsule rendered directly after the editable base name input.
        float const  extX = inputX + inputW + ctrlGap;
        ImVec2 const extMin{hdrOrigin.x + extX, hdrOrigin.y + ctrlY};
        ImVec2 const extMax{extMin.x + extW, extMin.y + ctrlH};
        float const  extR = std::round(6.0f * unit);
        hdrDraw->AddRectFilled(extMin, extMax, IM_COL32(0xff, 0xff, 0xff, 0x0d), extR);
        hdrDraw->AddRect(extMin, extMax, theme::kBorderSubtle, extR, 0, 1.0f);
        ImGui::SetWindowFontScale(kFontScaleMeta);
        float const groupW = iconLabelWidth(ICON_LOCK, kExtText, extGap);
        float const gx     = extMin.x + (extW - groupW) * 0.5f;
        float const iy     = sharedIconBaselineY(extMin.y, extMax.y);
        hdrDraw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {iconDrawX(ICON_LOCK, gx), iy},
            theme::kTextDim,
            ICON_LOCK
        );
        ImVec2 const extTextSz = ImGui::CalcTextSize(kExtText.data(), kExtText.data() + kExtText.size());
        hdrDraw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {gx + iconVisualWidth(ICON_LOCK) + extGap, extMin.y + (ctrlH - extTextSz.y) * 0.5f + textOpticalOffsetY()},
            theme::kTextSecondary,
            kExtText.data(),
            kExtText.data() + kExtText.size()
        );
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const cancelX = padX + innerW - buttonsW;
        ImGui::SetCursorPos({cancelX, buttonY});
        if (playback::ui::button(
                "##rb-inline-rename-cancel",
                playback::ui::ButtonProps{
                    .label            = cancelLabel,
                    .variant          = playback::ui::ButtonVariant::Secondary,
                    .explicitWidthPx  = cancelW,
                    .explicitHeightPx = ctrlH,
                }
            )) {
            vm.dispatch(browser::actions::CancelRename{});
        }

        float const saveX = cancelX + cancelW + ctrlGap;
        ImGui::SetCursorPos({saveX, buttonY});
        bool const canSave = renameErrorKey.empty() && !normalizedName.empty();
        if (playback::ui::button(
                "##rb-inline-rename-save",
                playback::ui::ButtonProps{
                    .label            = saveLabel,
                    .variant          = playback::ui::ButtonVariant::Primary,
                    .enabled          = canSave,
                    .explicitWidthPx  = saveW,
                    .explicitHeightPx = ctrlH,
                }
            )) {
            vm.dispatch(browser::actions::ConfirmRename{});
        }

        if (!renameErrorTxt.empty()) {
            ImGui::SetWindowFontScale(kFontScaleMeta);
            hdrDraw->AddText(
                ImGui::GetFont(),
                ImGui::GetFontSize(),
                {hdrOrigin.x + inputX, hdrOrigin.y + buttonY + ctrlH + std::round(4.0f * unit)},
                theme::kButtonDangerText,
                renameErrorTxt.c_str()
            );
            ImGui::SetWindowFontScale(kFontScaleBody);
        }
    } else {
        std::string const headerTitle =
            singleSelHeader ? (*singleSelHeader)->displayName() : "playback.replayBrowser.detailTitle"_tr();
        float const iconBtnSz   = std::round(isCompact ? (30.0f * dp) : (28.0f * scale));
        float const iconGapX    = std::round(10.0f * unit);
        float const iconY       = (headerH - iconBtnSz) * 0.5f;
        float       titleRightX = hdrOrigin.x + rootW - padX;
        float       rightCursor = rootW - padX;

        if (isOverlay) {
            rightCursor -= iconBtnSz;
            ImGui::SetCursorPos({rightCursor, iconY});
            if (playback::ui::iconButton(
                    "##rb-detail-close",
                    ICON_CLOSE,
                    playback::ui::ButtonProps{
                        .variant          = playback::ui::ButtonVariant::Ghost,
                        .shape            = core::ui::ShapeRole::Circle,
                        .explicitWidthPx  = iconBtnSz,
                        .explicitHeightPx = iconBtnSz,
                        .hitClipBounds    = core::ui::RectF{hdrOrigin.x, hdrOrigin.y, rootW, headerH},
            }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::SetDetailDrawerOpen{false});
            }
            rightCursor -= iconGapX;
        }

        if (singleSelHeader && (*singleSelHeader)->canOpen) {
            rightCursor -= iconBtnSz;
            ImGui::SetCursorPos({rightCursor, iconY});
            bool const renameClicked = playback::ui::iconButton(
                "##rb-detail-rename",
                "",
                playback::ui::ButtonProps{
                    .variant          = playback::ui::ButtonVariant::Ghost,
                    .shape            = core::ui::ShapeRole::Circle,
                    .explicitWidthPx  = iconBtnSz,
                    .explicitHeightPx = iconBtnSz,
                    .hitClipBounds    = core::ui::RectF{hdrOrigin.x, hdrOrigin.y, rootW, headerH},
            }
            );
            bool const   penHovered = ImGui::IsItemHovered();
            ImVec2 const penMin     = ImGui::GetItemRectMin();
            ImVec2 const penMax     = ImGui::GetItemRectMax();
            drawPencilGlyph(
                hdrDraw,
                {(penMin.x + penMax.x) * 0.5f, (penMin.y + penMax.y) * 0.5f},
                std::round(13.0f * unit),
                penHovered ? theme::kText : theme::kTextSecondary
            );
            tooltip("playback.replayBrowser.action.rename"_tr().c_str());
            if (renameClicked) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::OpenRenameDialog{});
            }
            rightCursor -= std::round(6.0f * unit);
        }

        titleRightX = hdrOrigin.x + rightCursor;
        ImGui::SetWindowFontScale(isCompact ? kFontScaleCardTitle : kFontScaleDetailTitle);
        drawEllipsizedText(
            headerTitle,
            {hdrOrigin.x + padX, hdrOrigin.y + (headerH - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY()},
            titleRightX,
            theme::kText
        );
        ImGui::SetWindowFontScale(kFontScaleBody);
    }

    hdrDraw->AddLine(
        {hdrOrigin.x, hdrOrigin.y + headerTotalH},
        {hdrOrigin.x + rootW, hdrOrigin.y + headerTotalH},
        theme::kBorderSubtle,
        1.0f
    );

    float const panelW = rootW;
    float const panelH = std::max(0.0f, rootH - headerTotalH);
    ImGui::SetCursorPos({0.0f, headerTotalH});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##rb-detail-content",
        {panelW, panelH},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Defensive multi-selection summary fallback if modal is ever shown with > 1 selected.
    if (ui.selectedIds.size() > 1) {
        std::uintmax_t selectedBytes{};
        for (auto const& item : ui.replays()) {
            if (ui.isSelected(item.replayId)) selectedBytes += item.fileSize;
        }
        std::string const countText = "playback.replayBrowser.selectedCount"_tr(ui.selectedIds.size());
        std::string const sizeText  = formatSize(selectedBytes);

        ImVec2 const origin = ImGui::GetWindowPos();
        ImDrawList*  draw   = ImGui::GetWindowDrawList();
        float        y      = padY;

        ImGui::SetWindowFontScale(kFontScaleDetailTitle);
        drawEllipsizedText(countText, {origin.x + padX, origin.y + y}, origin.x + padX + innerW, theme::kText);
        y += ImGui::GetFontSize() + std::round(6.0f * unit);

        ImGui::SetWindowFontScale(kFontScaleMeta);
        drawEllipsizedText(sizeText, {origin.x + padX, origin.y + y}, origin.x + padX + innerW, theme::kTextDim);
        y += ImGui::GetFontSize() + std::round(14.0f * unit);
        ImGui::SetWindowFontScale(kFontScaleBody);

        draw->AddLine(
            {origin.x + padX, origin.y + y},
            {origin.x + padX + innerW, origin.y + y},
            theme::kBorderSubtle,
            1.0f
        );
        y += std::round(14.0f * unit);

        float const delBtnH =
            isCompact ? std::max(std::round(44.0f * dp), uiMetrics.minHitSizePx) : std::round(36.0f * scale);
        ImGui::SetCursorPos({padX, y});
        std::string const delLabel = "playback.replayBrowser.action.deleteSelected"_tr(ui.selectedIds.size());
        if (playback::ui::button(
                "##rb-del-multi",
                playback::ui::ButtonProps{
                    .label            = delLabel,
                    .icon             = ICON_DELETE,
                    .variant          = playback::ui::ButtonVariant::Danger,
                    .explicitWidthPx  = innerW,
                    .explicitHeightPx = delBtnH,
                }
            )) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::OpenDeleteDialog{});
        }
        ImGui::EndChild();
        return;
    }

    auto const selectedOpt = ui.selectedReplay();
    if (!selectedOpt) {
        ImGui::SetWindowFontScale(kFontScaleEmptyIcon);
        ImVec2 const iconSz = ImGui::CalcTextSize(ICON_FILE_VIDEO);
        ImGui::SetWindowFontScale(kFontScaleBody);
        std::string const hint   = "playback.replayBrowser.selectForDetails"_tr();
        ImVec2 const      hintSz = ImGui::CalcTextSize(hint.c_str());
        float const       topY   = std::max(24.0f, panelH * 0.36f - iconSz.y * 0.5f);

        ImGui::SetWindowFontScale(kFontScaleEmptyIcon);
        ImGui::SetCursorPos({std::max(0.0f, (panelW - iconSz.x) * 0.5f), topY});
        ImGui::TextDisabled("%s", ICON_FILE_VIDEO);
        ImGui::SetWindowFontScale(kFontScaleBody);

        ImGui::SetCursorPos({std::max(0.0f, (panelW - hintSz.x) * 0.5f), topY + iconSz.y + std::round(10.0f * unit)});
        ImGui::TextDisabled("%s", hint.c_str());
        ImGui::EndChild();
        return;
    }

    auto const& replay         = **selectedOpt;
    bool const  supportsReveal = playback::ui::traits().supportsRevealPath;
    auto const  status         = replayStatusInfo(replay);
    float const primaryH =
        isCompact ? std::max(std::round(46.0f * dp), uiMetrics.minHitSizePx) : std::round(40.0f * scale);
    float const secondaryH = std::round((isCompact ? 40.0f : 36.0f) * unit);
    float const actionGap  = std::round(10.0f * unit);
    float const prevR      = std::round(8.0f * unit);

    auto drawHeroPreview = [&](ImVec2 localPos, float prevW, float prevH) {
        ImGui::SetCursorPos(localPos);
        ImVec2 const prevMin = ImGui::GetCursorScreenPos();
        ImVec2 const prevMax{prevMin.x + prevW, prevMin.y + prevH};
        drawPreview(replay, {prevW, prevH}, prevR, ImDrawFlags_RoundCornersAll, dp);

        ImDrawList* const dl = ImGui::GetWindowDrawList();
        dl->AddRect(prevMin, prevMax, theme::kBorderSubtle, prevR, 0, 1.0f);

        // Clickable preview opens playable replay; play ring reveals gently on pointer hover only.
        ImGui::SetCursorPos(localPos);
        bool const prevClicked = ImGui::InvisibleButton("##rb-detail-preview-hit", {prevW, prevH});
        bool const prevHovered = ImGui::IsItemHovered();
        if (prevHovered && replay.canOpen && !uiMetrics.isTouch()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        if (prevClicked && replay.canOpen) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::OpenSelected{});
        }

        float const detailPlayVis =
            (replay.canOpen && !uiMetrics.isTouch())
                ? mAnimator.animate("detail-play", replay.replayId, prevHovered ? 1.0f : 0.0f, true)
                : 0.0f;
        if (detailPlayVis > 0.01f) {
            float const playR = std::clamp(prevH * 0.17f, 16.0f * unit, 24.0f * unit);
            drawPlayCircleOverlay(
                dl,
                {(prevMin.x + prevMax.x) * 0.5f, (prevMin.y + prevMax.y) * 0.5f},
                playR,
                detailPlayVis,
                prevHovered
            );
        }

        ImGui::SetWindowFontScale(kFontScaleBadge);
        float const       durPadX = std::round(6.0f * unit);
        float const       durPadY = std::round(2.0f * unit);
        float const       durR    = std::round(5.0f * unit);
        std::string const durStr  = formatDurationCompact(replay);
        ImVec2 const      durSz   = measureCornerPill(durStr, durPadX, durPadY);
        float const       durIns  = std::round(7.0f * unit);
        drawCornerPill(
            dl,
            {prevMax.x - durIns - durSz.x, prevMax.y - durIns - durSz.y},
            durStr,
            kGlassDurationBg,
            kGlassDurationBorder,
            kGlassDurationText,
            durPadX,
            durPadY,
            durR
        );
        ImGui::SetWindowFontScale(kFontScaleBody);
    };

    auto drawStatusBlock = [&](float xLocal, float yStart, float maxW) -> float {
        float y = yStart;

        core::ui::ColorRole statusTone = core::ui::ColorRole::Success;
        if (!replay.canOpen) {
            statusTone = core::ui::ColorRole::Danger;
        } else if (replay.compatibilityMode == playback::core::format::ReplayCompatibilityMode::Upgrade
                   || replay.compatibilityMode == playback::core::format::ReplayCompatibilityMode::Downgrade) {
            statusTone = core::ui::ColorRole::Warning;
        }

        ImGui::SetWindowFontScale(kFontScaleBadge);
        ImGui::SetCursorPos({xLocal, y});
        playback::ui::statusBadge(status.stateLabel, statusTone, nullptr, true);
        float       rowLineH   = ImGui::GetItemRectSize().y;
        float const nextBadgeX = xLocal + ImGui::GetItemRectSize().x + std::round(6.0f * unit);
        if (!status.versionTag.empty() && nextBadgeX < xLocal + maxW) {
            ImGui::SetCursorPos({nextBadgeX, y});
            playback::ui::statusBadge(status.versionTag, core::ui::ColorRole::Tonal);
            rowLineH = std::max(rowLineH, ImGui::GetItemRectSize().y);
        }
        ImGui::SetWindowFontScale(kFontScaleMeta);

        y += rowLineH + std::round(6.0f * unit);

        // Wrapped problem callout or compatibility note so warning text is never truncated.
        if (!replay.canOpen && !replay.problem.empty()) {
            std::string const probText = "playback.replayBrowser.problemValue"_tr(replay.problem);
            ImGui::SetWindowFontScale(kFontScaleBody);
            ImGui::SetCursorPos({xLocal, y});
            ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kButtonDanger);
            ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonDangerBorder);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, std::round(6.0f * unit));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(10.0f * unit), std::round(8.0f * unit)});
            ImGui::BeginChild(
                "##rb-problem-box",
                {maxW, 0.0f},
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding
            );
            ImGui::SetWindowFontScale(kFontScaleMeta);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDangerText);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(probText.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::SetWindowFontScale(kFontScaleBody);
            float const boxH = ImGui::GetWindowHeight();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            y += boxH + std::round(6.0f * unit);
        } else if (!status.compatNote.empty()) {
            using playback::core::format::ReplayCompatibilityMode;
            ImU32 const noteCol = (replay.compatibilityMode == ReplayCompatibilityMode::SameProtocol)
                                    ? theme::kTextDim
                                    : compatModeColor(replay.compatibilityMode);
            ImGui::SetCursorPos({xLocal, y});
            ImGui::PushStyleColor(ImGuiCol_Text, noteCol);
            ImGui::PushTextWrapPos(xLocal + maxW);
            ImGui::TextUnformatted(status.compatNote.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            y = ImGui::GetCursorPosY() + std::round(4.0f * unit);
        }

        ImGui::SetWindowFontScale(kFontScaleBody);
        return y;
    };

    auto drawMetadataRows = [&](float xLocal, float yStart, float maxW, float rowH, bool includeFilePath) -> float {
        ImVec2 const      winPos = ImGui::GetWindowPos();
        ImVec2 const      origin{winPos.x - ImGui::GetScrollX(), winPos.y - ImGui::GetScrollY()};
        ImDrawList* const dl = ImGui::GetWindowDrawList();

        std::string const worldVal =
            replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
        std::string const durationVal = formatDurationCompact(replay);
        std::string const sizeVal     = formatSize(replay.fileSize);
        std::string const modifiedVal = formatModifiedTime(replay.lastModified, false);
        std::string const fullPathVal = replay.path.generic_string();

        struct DetailFieldRow {
            std::string label;
            std::string value;
            ImU32       valueColor;
            bool        showFullTooltip;
        };
        std::vector<DetailFieldRow> rows;
        rows.reserve((inlineRename ? 1 : 0) + (includeFilePath ? 5 : 4));
        if (inlineRename) {
            std::string const previewName = "新文件名: " + normalizedName + ".playback";
            ImU32 const       previewCol =
                renameErrorKey.empty() && !normalizedName.empty() ? theme::kAccent : theme::kButtonDangerText;
            rows.push_back({"", previewName, previewCol, true});
        }
        rows.push_back({"playback.replayBrowser.field.world"_tr(), worldVal, theme::kText, false});
        rows.push_back({"playback.replayBrowser.field.duration"_tr(), durationVal, theme::kText, false});
        rows.push_back({"playback.replayBrowser.field.size"_tr(), sizeVal, theme::kText, false});
        rows.push_back({"playback.replayBrowser.field.modified"_tr(), modifiedVal, theme::kText, false});
        if (includeFilePath && !fullPathVal.empty()) {
            rows.push_back({"playback.replayBrowser.field.filePath"_tr(), fullPathVal, theme::kTextSecondary, true});
        }

        float const rowGapX  = std::round(12.0f * unit);
        float const rowLeft  = origin.x + xLocal;
        float const rowRight = rowLeft + maxW;
        float       y        = yStart;

        ImGui::SetWindowFontScale(kFontScaleMeta);
        float const kvFontH = ImGui::GetFontSize();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            float const rowTop = origin.y + y;
            float const textY  = rowTop + (rowH - kvFontH) * 0.5f + textOpticalOffsetY();
            float const labelW = std::min(textWidth(rows[i].label), maxW * 0.44f);
            drawEllipsizedText(rows[i].label, {rowLeft, textY}, rowLeft + labelW + 2.0f, theme::kTextDim);

            float const       valMaxW   = std::max(24.0f, maxW - labelW - rowGapX);
            std::string const fittedVal = ellipsizeText(rows[i].value, valMaxW);
            float const       valW      = textWidth(fittedVal);
            float const valX = rows[i].label.empty() ? rowLeft : std::max(rowLeft + labelW + rowGapX, rowRight - valW);
            drawEllipsizedText(fittedVal, {valX, textY}, rowRight, rows[i].valueColor);

            if (rows[i].showFullTooltip && uiMetrics.enableHoverTooltips
                && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
                && ImGui::IsMouseHoveringRect({rowLeft, rowTop}, {rowRight, rowTop + rowH})) {
                ImGui::SetTooltip("%s", rows[i].value.c_str());
            }

            y += rowH;
            if (i + 1 < rows.size()) {
                dl->AddLine({rowLeft, origin.y + y}, {rowRight, origin.y + y}, theme::kBorderSubtle, 1.0f);
            }
        }
        ImGui::SetWindowFontScale(kFontScaleBody);
        return y;
    };

    auto drawActionStack = [&](float xLocal, float yStart, float stackW) {
        ImGui::SetCursorPos({xLocal, yStart});
        std::string const openLabel = "playback.replayBrowser.action.openEditor"_tr();
        if (playback::ui::button(
                "##rb-open-editor",
                playback::ui::ButtonProps{
                    .label = openLabel,
                    .icon =
                        iconLabelWidth(ICON_PLAY, openLabel, iconGap) + 16.0f * unit <= stackW ? ICON_PLAY : nullptr,
                    .variant          = playback::ui::ButtonVariant::Primary,
                    .enabled          = replay.canOpen && !inlineRename,
                    .explicitWidthPx  = stackW,
                    .explicitHeightPx = primaryH,
                }
            )) {
            cancelPendingDetailOpen();
            vm.dispatch(browser::actions::OpenSelected{});
        }

        float const       secY        = yStart + primaryH + actionGap;
        float const       fitPad      = std::round(16.0f * unit);
        std::string const renameLabel = "playback.replayBrowser.action.rename"_tr();
        std::string const deleteLabel = "playback.replayBrowser.action.delete"_tr();

        if (!supportsReveal) {
            float const halfW       = std::floor((stackW - actionGap) * 0.5f);
            float const secondHalfW = stackW - halfW - actionGap;

            ImGui::SetCursorPos({xLocal, secY});
            std::string const fittedRename = ellipsizeText(renameLabel, std::max(16.0f, halfW - fitPad));
            if (playback::ui::button(
                    "##rb-rename",
                    playback::ui::ButtonProps{
                        .label            = fittedRename,
                        .variant          = playback::ui::ButtonVariant::Secondary,
                        .enabled          = replay.canOpen,
                        .explicitWidthPx  = halfW,
                        .explicitHeightPx = secondaryH,
                    }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::OpenRenameDialog{});
            }
            if (fittedRename != renameLabel) tooltip(renameLabel.c_str());

            ImGui::SetCursorPos({xLocal + halfW + actionGap, secY});
            bool const showDeleteIcon = iconLabelWidth(ICON_DELETE, deleteLabel, iconGap) + fitPad <= secondHalfW;
            std::string const fittedDelete =
                showDeleteIcon ? deleteLabel : ellipsizeText(deleteLabel, std::max(16.0f, secondHalfW - fitPad));
            if (playback::ui::button(
                    "##rb-delete",
                    playback::ui::ButtonProps{
                        .label            = fittedDelete,
                        .icon             = showDeleteIcon ? ICON_DELETE : nullptr,
                        .variant          = playback::ui::ButtonVariant::Danger,
                        .explicitWidthPx  = secondHalfW,
                        .explicitHeightPx = secondaryH,
                    }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::OpenDeleteDialog{});
            }
            if (fittedDelete != deleteLabel) tooltip(deleteLabel.c_str());
        } else {
            float const available = stackW - actionGap * 2.0f;
            float const thirdW    = std::floor(available / 3.0f);
            float const folderMin = std::min(thirdW, std::ceil(iconVisualWidth(ICON_FOLDER_OPEN) + fitPad));
            float const renameW =
                std::min(std::max(thirdW, textWidth(renameLabel) + fitPad), available - folderMin - thirdW);
            float const lastW =
                std::min(std::max(thirdW, textWidth(deleteLabel) + fitPad), available - renameW - folderMin);
            float const folderW = available - renameW - lastW;

            ImGui::SetCursorPos({xLocal, secY});
            std::string const fittedRename = ellipsizeText(renameLabel, std::max(16.0f, renameW - fitPad));
            if (playback::ui::button(
                    "##rb-rename",
                    playback::ui::ButtonProps{
                        .label            = fittedRename,
                        .variant          = playback::ui::ButtonVariant::Secondary,
                        .enabled          = replay.canOpen,
                        .explicitWidthPx  = renameW,
                        .explicitHeightPx = secondaryH,
                    }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::OpenRenameDialog{});
            }
            if (fittedRename != renameLabel) tooltip(renameLabel.c_str());

            ImGui::SetCursorPos({xLocal + renameW + actionGap, secY});
            std::string const folderLabel = "playback.replayBrowser.action.showInFolder"_tr();
            bool const showFolderWithIco  = iconLabelWidth(ICON_FOLDER_OPEN, folderLabel, iconGap) + fitPad <= folderW;
            bool const showFolderText     = !showFolderWithIco && (textWidth(folderLabel) + fitPad <= folderW);
            char const* const      folderIcon = showFolderText ? nullptr : ICON_FOLDER_OPEN;
            std::string_view const folderText =
                (showFolderWithIco || showFolderText) ? std::string_view{folderLabel} : std::string_view{};
            if (playback::ui::button(
                    "##rb-folder",
                    playback::ui::ButtonProps{
                        .label            = folderText,
                        .icon             = folderIcon,
                        .variant          = playback::ui::ButtonVariant::Secondary,
                        .explicitWidthPx  = folderW,
                        .explicitHeightPx = secondaryH,
                    }
                )) {
                vm.dispatch(browser::actions::ShowInFolder{replay.path});
            }
            tooltip(folderLabel.c_str());

            ImGui::SetCursorPos({xLocal + stackW - lastW, secY});
            bool const        showDeleteIcon = iconLabelWidth(ICON_DELETE, deleteLabel, iconGap) + fitPad <= lastW;
            std::string const fittedDelete =
                showDeleteIcon ? deleteLabel : ellipsizeText(deleteLabel, std::max(16.0f, lastW - fitPad));
            if (playback::ui::button(
                    "##rb-delete",
                    playback::ui::ButtonProps{
                        .label            = fittedDelete,
                        .icon             = showDeleteIcon ? ICON_DELETE : nullptr,
                        .variant          = playback::ui::ButtonVariant::Danger,
                        .explicitWidthPx  = lastW,
                        .explicitHeightPx = secondaryH,
                    }
                )) {
                cancelPendingDetailOpen();
                vm.dispatch(browser::actions::OpenDeleteDialog{});
            }
            if (fittedDelete != deleteLabel) tooltip(deleteLabel.c_str());
        }
    };

    float const actionStackH = primaryH + actionGap + secondaryH;
    bool const  isTwoColumn  = panelW >= panelH * 1.15f && panelW >= std::round(480.0f * unit)
                          && panelH >= actionStackH + padY * 2.0f + std::round(40.0f * unit);

    if (isTwoColumn) {
        float const colGap = std::round(isCompact ? (16.0f * dp) : (24.0f * scale));
        float const innerH = std::max(1.0f, panelH - padY * 2.0f);
        float const leftW  = std::floor((innerW - colGap) * 0.52f);
        float const rightW = std::max(1.0f, innerW - colGap - leftW);
        float const rightX = padX + leftW + colGap;

        // Quiet vertical hairline separating hero preview column from metadata & actions column.
        ImVec2 const bodyPos = ImGui::GetWindowPos();
        float const  divX    = bodyPos.x + padX + leftW + std::floor(colGap * 0.5f);
        ImGui::GetWindowDrawList()
            ->AddLine({divX, bodyPos.y + padY}, {divX, bodyPos.y + padY + innerH}, theme::kBorderSubtle, 1.0f);

        // Left column: 16:9 hero preview + status dot/version pill + wrapped compatibility/error note.
        ImGui::SetCursorPos({padX, padY});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
        ImGui::BeginChild("##rb-detail-left", {leftW, innerH}, false, ImGuiWindowFlags_None);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const statusBlockH = std::round(isCompact ? (58.0f * dp) : (68.0f * scale));
        float const maxPrevH     = std::max(std::round(72.0f * unit), innerH - statusBlockH);
        float const prevW        = std::min(leftW, maxPrevH * (16.0f / 9.0f));
        float const prevH        = std::round(prevW * 9.0f / 16.0f);
        float const prevX        = std::floor((leftW - prevW) * 0.5f);

        drawHeroPreview({prevX, 0.0f}, prevW, prevH);
        float const leftEndY = drawStatusBlock(0.0f, prevH + std::round(10.0f * unit), leftW);
        ImGui::SetCursorPos({0.0f, leftEndY});
        ImGui::Dummy({0.0f, 0.0f});
        ImGui::EndChild();

        // Right column: flat de-boxed KV metadata above + bottom-pinned action stack below.
        float const actionTopGap   = std::round((isCompact ? 10.0f : 14.0f) * unit);
        float const metaAvailH     = std::max(0.0f, innerH - actionStackH - actionTopGap);
        float const baseRowH       = std::round(isCompact ? (18.0f * dp) : (30.0f * scale));
        float const minCompactH    = std::ceil(ImGui::GetFontSize() * kFontScaleMeta) + std::round(4.0f * dp);
        float const minDesktopRowH = std::round(26.0f * scale);
        bool const  showPathRow    = !isCompact && supportsReveal && metaAvailH >= minDesktopRowH * 5.0f + 2.0f;
        float       rowH           = baseRowH;
        if (isCompact) {
            rowH = std::max(minCompactH, std::min(baseRowH, std::floor((metaAvailH - 2.0f) * 0.25f)));
        } else if (showPathRow) {
            rowH = std::clamp(std::floor((metaAvailH - 2.0f) / 5.0f), minDesktopRowH, baseRowH);
        }

        ImGui::SetCursorPos({rightX, padY});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
        ImGui::BeginChild("##rb-detail-meta", {rightW, metaAvailH}, false, ImGuiWindowFlags_None);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const metaEndY = drawMetadataRows(0.0f, 0.0f, rightW, rowH, showPathRow);
        ImGui::SetCursorPos({0.0f, metaEndY});
        ImGui::Dummy({0.0f, 0.0f});
        ImGui::EndChild();

        drawActionStack(rightX, padY + innerH - actionStackH, rightW);
        ImGui::EndChild();
        return;
    }

    // Narrow / portrait fallback: vertical single-column hero preview -> status -> flat KV -> pinned actions.
    float const actPadY     = std::round((isCompact ? 10.0f : 14.0f) * unit);
    float const actionZoneH = actPadY * 2.0f + actionStackH;
    bool const  pinActions  = panelH >= actionZoneH + std::round(40.0f * unit);
    float const scrollH     = pinActions ? panelH - actionZoneH : panelH;

    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
    ImGuiWindowFlags scrollFlags = isCompact ? ImGuiWindowFlags_NoScrollbar : ImGuiWindowFlags_None;
    ImGui::BeginChild("##rb-detail-scroll", {panelW, scrollH}, false, scrollFlags);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    float       y        = padY;
    float const maxPrevH = std::clamp(panelH * 0.28f, std::round(68.0f * unit), std::round(150.0f * unit));
    float const prevW    = std::min(innerW, maxPrevH * (16.0f / 9.0f));
    float const prevH    = std::round(prevW * 9.0f / 16.0f);
    float const prevX    = padX + std::floor((innerW - prevW) * 0.5f);

    drawHeroPreview({prevX, y}, prevW, prevH);
    y += prevH + std::round(10.0f * unit);
    y  = drawStatusBlock(padX, y, innerW) + std::round(4.0f * unit);

    float const rowH = std::round(isCompact ? (30.0f * dp) : (29.0f * scale));
    y                = drawMetadataRows(padX, y, innerW, rowH, !isCompact && supportsReveal);
    if (!pinActions) {
        ImGui::SetWindowFontScale(kFontScaleBody);
        drawActionStack(padX, y + actPadY, innerW);
        y += actPadY + actionStackH;
    }
    ImGui::SetCursorPos({padX, y});
    ImGui::Dummy({1.0f, padY});
    ImGui::EndChild();
    if (!pinActions) {
        ImGui::EndChild();
        return;
    }

    ImVec2 const bodyPos = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(
        {bodyPos.x, bodyPos.y + scrollH},
        {bodyPos.x + panelW, bodyPos.y + scrollH},
        theme::kBorderSubtle,
        1.0f
    );
    drawActionStack(padX, scrollH + actPadY, innerW);
    ImGui::EndChild();
}

void SelectReplayScreen::drawPreview(
    playback::state::ReplayBrowserEntry const& replay,
    ImVec2                                     size,
    float                                      rounding,
    ImDrawFlags                                roundFlags,
    float                                      dp
) {
    auto start = ImGui::GetCursorScreenPos();
    auto end   = ImVec2(start.x + size.x, start.y + size.y);
    if (!ImGui::IsRectVisible(start, end)) {
        ImGui::Dummy(size);
        return;
    }
    auto* const drawList = ImGui::GetWindowDrawList();
    bool const  isBroken = !replay.canOpen;

    // Editorial subtle gradient backdrop clipped cleanly to target corner rounding.
    ImU32 const gradTop = isBroken ? IM_COL32(0x22, 0x16, 0x19, 0xff) : IM_COL32(0x1a, 0x1f, 0x2a, 0xff);
    ImU32 const gradBot = isBroken ? IM_COL32(0x13, 0x11, 0x16, 0xff) : IM_COL32(0x11, 0x14, 0x1b, 0xff);
    drawRoundedVerticalGradient(drawList, start, end, gradTop, gradBot, rounding, roundFlags);

    auto  texture = playback::editor::graphics::overlayRenderer().acquireReplayThumbnailTexture(replay.path);
    float shown   = 1.0f;
    if (texture) {
        // Only thumbnails that were seen loading fade in; cached ones appear at once.
        if (auto load = mPreviewLoads.find(replay.replayId); load != mPreviewLoads.end()) {
            load->second.fade =
                playback::editor::ui::advanceAnimation(load->second.fade, 1.0f, ImGui::GetIO().DeltaTime);
            shown = load->second.fade;
            if (shown >= 1.0f) mPreviewLoads.erase(load);
        }
        // Thumbnail sources are 16:9; center-crop to target aspect without stretching.
        constexpr float sourceAspect = 16.0f / 9.0f;
        float const     targetAspect = size.x / std::max(1.0f, size.y);
        ImVec2          uv0{0.0f, 0.0f};
        ImVec2          uv1{1.0f, 1.0f};
        if (targetAspect < sourceAspect) {
            float const visibleWidth = targetAspect / sourceAspect;
            uv0.x                    = (1.0f - visibleWidth) * 0.5f;
            uv1.x                    = 1.0f - uv0.x;
        } else if (targetAspect > sourceAspect) {
            float const visibleHeight = sourceAspect / targetAspect;
            uv0.y                     = (1.0f - visibleHeight) * 0.5f;
            uv1.y                     = 1.0f - uv0.y;
        }
        auto const alpha = static_cast<int>(std::lround(shown * 255.0f));
        drawList->AddImageRounded(texture, start, end, uv0, uv1, IM_COL32(255, 255, 255, alpha), rounding, roundFlags);
        ImGui::Dummy(size);
        return;
    }

    float const safeDp = (std::isfinite(dp) && dp > 0.25f) ? dp : 1.0f;
    float const minDim = std::min(size.x, size.y);

    // Subtle viewfinder corner frame brackets on medium/large previews.
    if (minDim >= 52.0f) {
        float const  ins        = std::clamp(minDim * 0.10f, 6.0f, 12.0f);
        float const  arm        = std::clamp(minDim * 0.11f, 6.0f, 11.0f);
        ImU32 const  bracketCol = isBroken ? IM_COL32(0xef, 0x44, 0x44, 0x1c) : IM_COL32(0xff, 0xff, 0xff, 0x0d);
        ImVec2 const bMin{start.x + ins, start.y + ins};
        ImVec2 const bMax{end.x - ins, end.y - ins};
        drawList->AddLine(bMin, {bMin.x + arm, bMin.y}, bracketCol, 1.0f);
        drawList->AddLine(bMin, {bMin.x, bMin.y + arm}, bracketCol, 1.0f);
        drawList->AddLine({bMax.x, bMin.y}, {bMax.x - arm, bMin.y}, bracketCol, 1.0f);
        drawList->AddLine({bMax.x, bMin.y}, {bMax.x, bMin.y + arm}, bracketCol, 1.0f);
        drawList->AddLine({bMin.x, bMax.y}, {bMin.x + arm, bMax.y}, bracketCol, 1.0f);
        drawList->AddLine({bMin.x, bMax.y}, {bMin.x, bMax.y - arm}, bracketCol, 1.0f);
        drawList->AddLine(bMax, {bMax.x - arm, bMax.y}, bracketCol, 1.0f);
        drawList->AddLine(bMax, {bMax.x, bMax.y - arm}, bracketCol, 1.0f);
    }

    // Track load wait for playable replays without thumbnails and show caption only when tall enough.
    float      captionAlpha = 0.0f;
    bool const showCaption  = !isBroken && size.y >= 88.0f * safeDp;
    if (!isBroken) {
        auto& load  = mPreviewLoads[replay.replayId];
        load.wait  += ImGui::GetIO().DeltaTime;
        load.fade   = 0.0f;
        if (showCaption) {
            captionAlpha = std::clamp((load.wait - 0.45f) / 0.25f, 0.0f, 1.0f);
        }
    }

    float const  radius = std::clamp(minDim * 0.20f, 12.0f, 24.0f);
    float const  capGap = std::round(7.0f * safeDp);
    float const  capH   = ImGui::GetFontSize() * kFontScaleBadge;
    float const  yShift = (showCaption && captionAlpha > 0.01f) ? -((capGap + capH) * 0.45f * captionAlpha) : 0.0f;
    ImVec2 const center{(start.x + end.x) * 0.5f, (start.y + end.y) * 0.5f + yShift};

    if (isBroken) {
        drawList->AddCircleFilled(center, radius, IM_COL32(0xef, 0x44, 0x44, 0x1c), 28);
        drawList->AddCircle(center, radius, IM_COL32(0xef, 0x44, 0x44, 0x38), 28, 1.0f);
        drawList->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                centeredIconX(ICON_WARNING, center.x - radius, center.x + radius),
                centeredIconY(ICON_WARNING, center.y - radius, center.y + radius),
            },
            IM_COL32(0xf4, 0x7b, 0x7b, 0xd8),
            ICON_WARNING
        );
    } else {
        drawList->AddCircleFilled(center, radius, IM_COL32(0xff, 0xff, 0xff, 0x0b), 28);
        drawList->AddCircle(center, radius, IM_COL32(0xff, 0xff, 0xff, 0x0e), 28, 1.0f);
        drawList->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                centeredIconX(ICON_FILE_VIDEO, center.x - radius, center.x + radius),
                centeredIconY(ICON_FILE_VIDEO, center.y - radius, center.y + radius),
            },
            IM_COL32(0xff, 0xff, 0xff, 0x3d),
            ICON_FILE_VIDEO
        );

        if (showCaption && captionAlpha > 0.01f) {
            ImGui::SetWindowFontScale(kFontScaleBadge);
            std::string const msg = "playback.replayBrowser.previewUnavailable"_tr();
            ImVec2 const      ts  = ImGui::CalcTextSize(msg.c_str());
            drawList->AddText(
                ImGui::GetFont(),
                ImGui::GetFontSize(),
                {center.x - ts.x * 0.5f, center.y + radius + capGap + textOpticalOffsetY()},
                theme::withAlpha(theme::kTextDim, static_cast<int>(std::lround(captionAlpha * 185.0f))),
                msg.c_str()
            );
            ImGui::SetWindowFontScale(kFontScaleBody);
        }
    }
    ImGui::Dummy(size);
}

void SelectReplayScreen::drawDeleteDialog(browser::ReplayBrowserViewModel& vm) {
    namespace ui                   = playback::editor::ui;
    auto const&           uiState  = vm.uiState();
    constexpr char const* deleteId = "##delete-replay";
    if (uiState.deleteDialogOpen && !ImGui::IsPopupOpen(deleteId)) ImGui::OpenPopup(deleteId);
    if (ui::beginMessageDialog(
            deleteId,
            ICON_DELETE,
            theme::kError,
            "playback.replayBrowser.dialog.delete.title"_tr(),
            kFontScaleBody
        )) {
        if (!uiState.deleteDialogOpen) {
            ImGui::CloseCurrentPopup();
            ui::endMessageDialog();
            return;
        }
        ui::dialogText("playback.replayBrowser.dialog.delete.confirm"_tr());
        ui::dialogText("playback.replayBrowser.dialog.delete.irreversible"_tr(), true);
        std::string const cancel        = "playback.replayBrowser.dialog.cancel"_tr();
        std::string const confirmDelete = "playback.replayBrowser.dialog.delete.confirmButton"_tr();
        int const         choice = replayDialogActions(cancel, confirmDelete, playback::ui::ButtonVariant::Danger);
        if (choice == 1) {
            vm.dispatch(browser::actions::ConfirmDelete{});
            ImGui::CloseCurrentPopup();
        } else if (choice == 0) {
            vm.dispatch(browser::actions::CancelDelete{});
            ImGui::CloseCurrentPopup();
        }
        ui::endMessageDialog();
    }
    if (!uiState.domain.error.empty()) {
        constexpr char const* errorId = "##replay-operation-failed";
        ImGui::OpenPopup(errorId);
        if (ui::beginMessageDialog(
                errorId,
                ICON_WARNING,
                theme::kError,
                "playback.replayBrowser.dialog.operationFailed"_tr(),
                kFontScaleBody
            )) {
            ui::dialogText(uiState.domain.error, true);
            std::string const ok = "playback.replayBrowser.dialog.ok"_tr();
            if (ui::dialogButtons({
                    ui::DialogButton{ok, ui::DialogButtonKind::Primary, false},
            })
                == 0) {
                vm.dispatch(browser::actions::ClearError{});
                ImGui::CloseCurrentPopup();
            }
            ui::endMessageDialog();
        }
    }
}

void SelectReplayScreen::drawRenameDialog(browser::ReplayBrowserViewModel& vm) {
    auto const&           uiState  = vm.uiState();
    auto                  replay   = uiState.selectedReplay();
    constexpr char const* renameId = "##rename-replay";
    if (uiState.renameDialogOpen && !ImGui::IsPopupOpen(renameId)) {
        ImGui::OpenPopup(renameId);
    }
    namespace ui = playback::editor::ui;
    if (!ui::beginMessageDialog(
            renameId,
            ICON_FILE,
            theme::kAccent,
            "playback.replayBrowser.dialog.rename.title"_tr(),
            kFontScaleBody
        ))
        return;

    if (!uiState.renameDialogOpen) {
        ImGui::CloseCurrentPopup();
        ui::endMessageDialog();
        return;
    }

    ui::dialogText("playback.replayBrowser.dialog.rename.description"_tr(), true);

    std::array<char, 256> buffer{};
    std::copy_n(uiState.renameBuffer.data(), std::min(uiState.renameBuffer.size(), buffer.size() - 1), buffer.data());
    ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::kInputBg);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, theme::kInputBgHover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, theme::kInputBgActive);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {10.0f, 8.0f});
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-FLT_MIN);
    bool const edited =
        ImGui::InputText("##rename-input", buffer.data(), buffer.size(), ImGuiInputTextFlags_AutoSelectAll);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    if (edited) {
        vm.dispatch(browser::actions::SetRenameBuffer{std::string(buffer.data())});
    }

    std::string const cancel    = "playback.replayBrowser.dialog.cancel"_tr();
    std::string const save      = "playback.replayBrowser.dialog.rename.save"_tr();
    bool const        emptyName = trimView(vm.uiState().renameBuffer).empty();
    int const         choice =
        replayDialogActions(cancel, save, playback::ui::ButtonVariant::Primary, !emptyName && replay.has_value());
    if (choice == 1) {
        vm.dispatch(browser::actions::ConfirmRename{});
        ImGui::CloseCurrentPopup();
    } else if (choice == 0) {
        vm.dispatch(browser::actions::CancelRename{});
        ImGui::CloseCurrentPopup();
    }

    ui::endMessageDialog();
}

} // namespace playback::screen::select_replay
