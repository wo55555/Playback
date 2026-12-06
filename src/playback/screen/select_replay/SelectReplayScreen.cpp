#include "SelectReplayScreen.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/ports/PlatformHost.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/utils/PathUtils.h"
#include "playback/utils/ShellUtils.h"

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
#include <utility>

namespace playback::screen::select_replay {

using namespace playback::i18n::literals;
namespace theme = playback::editor::ui::theme;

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
constexpr ImU32 kSurfaceScrim         = IM_COL32(0x06, 0x08, 0x0c, 0x99);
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
constexpr ImU32 kGhostHover           = IM_COL32(0xff, 0xff, 0xff, 0x12); // ~7%
constexpr ImU32 kGhostActive          = IM_COL32(0xff, 0xff, 0xff, 0x1c); // ~11%
constexpr ImU32 kIconHoverFill        = IM_COL32(0xff, 0xff, 0xff, 0x17); // ~9%
constexpr ImU32 kIconActiveFill       = IM_COL32(0xff, 0xff, 0xff, 0x24); // ~14%

[[nodiscard]] playback::state::EditorAction makeAction(playback::state::EditorActionType type) {
    playback::state::EditorAction action{};
    action.type = type;
    return action;
}

[[nodiscard]] std::string_view trimView(std::string_view text) noexcept {
    auto isSpace = [](char ch) noexcept {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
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

[[nodiscard]] float uiScaleFor(core::ui::UiTokens const& tokens) noexcept {
    return (std::isfinite(tokens.scale) && tokens.scale > 0.25f) ? tokens.scale : 1.0f;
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
    int const totalSeconds = std::max(0, rawTicks / 20);
    int const hours        = totalSeconds / 3600;
    int const minutes      = (totalSeconds % 3600) / 60;
    int const seconds      = totalSeconds % 60;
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
    std::time_t const t = std::chrono::system_clock::to_time_t(sysTime);
    std::tm           tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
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
    ImVec2 const rawSz   = measureDotPill(text, padX, padY, dotDiameter, dotGap);
    float const  pillW   = (maxWidth > 0.0f) ? std::min(rawSz.x, maxWidth) : rawSz.x;
    float const  pillH   = rawSz.y;
    float const  pillR   = pillH * 0.5f;
    ImVec2 const pMin    = topLeft;
    ImVec2 const pMax{topLeft.x + pillW, topLeft.y + pillH};

    draw->AddRectFilled(pMin, pMax, bgColor, pillR);
    if ((borderColor & IM_COL32_A_MASK) != 0) {
        draw->AddRect(pMin, pMax, borderColor, pillR, 0, 1.0f);
    }

    float const dotR = dotDiameter * 0.5f;
    ImVec2 const dotCenter{pMin.x + padX + dotR, pMin.y + pillH * 0.5f};
    draw->AddCircleFilled(dotCenter, dotR, dotColor, 16);

    float const textX   = pMin.x + padX + dotDiameter + dotGap;
    float const clipR   = pMax.x - padX;
    ImVec2 const ts     = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    float const textY   = pMin.y + (pillH - ts.y) * 0.5f + textOpticalOffsetY();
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
    if (!playback::editor::ui::metrics::activeTokens().enableHoverTooltips) return;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", text);
}

[[nodiscard]] std::string sortLabel(BrowserSort sort) {
    switch (sort) {
    case BrowserSort::ReplayName:
        return "playback.replayBrowser.sort.name"_tr();
    case BrowserSort::WorldName:
        return "playback.replayBrowser.sort.world"_tr();
    case BrowserSort::Duration:
        return "playback.replayBrowser.sort.duration"_tr();
    case BrowserSort::FileSize:
        return "playback.replayBrowser.sort.size"_tr();
    default:
        return "playback.replayBrowser.sort.date"_tr();
    }
}

[[nodiscard]] int compareText(std::string_view left, std::string_view right) {
    auto lower = [](std::string_view value) {
        std::string result(value);
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return result;
    };
    auto const normalizedLeft  = lower(left);
    auto const normalizedRight = lower(right);
    if (normalizedLeft < normalizedRight) return -1;
    if (normalizedLeft > normalizedRight) return 1;
    return 0;
}

[[nodiscard]] std::string filterLabel(ReplayFilter filter) {
    switch (filter) {
    case ReplayFilter::Playable:
        return "playback.replayBrowser.filter.playable"_tr();
    case ReplayFilter::Broken:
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

enum class ActionButtonTone { Ghost, Subtle, Secondary, Primary, Danger };

bool styledButton(
    char const*      id,
    char const*      icon,
    std::string_view text,
    ImVec2           size,
    ActionButtonTone tone,
    float            rounding,
    float            iconGap,
    char const*      trailingIcon = nullptr
) {
    ImU32 bg          = theme::kSurfaceInteractive;
    ImU32 bgHover     = theme::kSurfaceHover;
    ImU32 bgActive    = theme::kSurfaceActive;
    ImU32 borderColor = theme::kBorder;
    ImU32 borderHover = theme::kBorderStrong;
    ImU32 fgColor     = theme::kText;
    ImU32 fgHover     = theme::kText;
    bool  topSheen    = false;

    switch (tone) {
    case ActionButtonTone::Ghost:
        bg          = IM_COL32(0, 0, 0, 0);
        bgHover     = kGhostHover;
        bgActive    = kGhostActive;
        borderColor = IM_COL32(0, 0, 0, 0);
        borderHover = IM_COL32(0, 0, 0, 0);
        fgColor     = theme::kTextSecondary;
        fgHover     = theme::kText;
        break;
    case ActionButtonTone::Primary:
        bg          = theme::kButtonPrimary;
        bgHover     = theme::kButtonPrimaryHover;
        bgActive    = theme::kButtonPrimaryActive;
        borderColor = theme::kButtonPrimaryBorder;
        borderHover = IM_COL32(0x93, 0xc5, 0xfd, 0x64);
        fgColor     = IM_COL32(0xff, 0xff, 0xff, 0xff);
        fgHover     = IM_COL32(0xff, 0xff, 0xff, 0xff);
        topSheen    = true;
        break;
    case ActionButtonTone::Danger:
        bg          = theme::kButtonDanger;
        bgHover     = theme::kButtonDangerHover;
        bgActive    = theme::kButtonDangerActive;
        borderColor = theme::kButtonDangerBorder;
        borderHover = IM_COL32(0xef, 0x44, 0x44, 0x60);
        fgColor     = theme::kButtonDangerText;
        fgHover     = IM_COL32(0xfc, 0xa5, 0xa5, 0xff);
        break;
    case ActionButtonTone::Subtle:
        bg          = theme::kSurfaceRaised;
        bgHover     = theme::kSurfaceInteractive;
        bgActive    = theme::kSurfaceActive;
        borderColor = theme::kBorderSubtle;
        borderHover = theme::kBorder;
        fgColor     = theme::kText;
        fgHover     = theme::kText;
        break;
    case ActionButtonTone::Secondary:
    default:
        bg          = theme::kSurfaceInteractive;
        bgHover     = theme::kSurfaceHover;
        bgActive    = theme::kSurfaceActive;
        borderColor = theme::kBorder;
        borderHover = theme::kBorderStrong;
        fgColor     = theme::kText;
        fgHover     = theme::kText;
        break;
    }

    bool const   clicked = ImGui::InvisibleButton(id, size);
    bool const   hovered = ImGui::IsItemHovered();
    bool const   held    = ImGui::IsItemActive();
    ImVec2 const pMin    = ImGui::GetItemRectMin();
    ImVec2 const pMax    = ImGui::GetItemRectMax();
    ImDrawList*  draw    = ImGui::GetWindowDrawList();

    ImU32 const fill      = held ? bgActive : (hovered ? bgHover : bg);
    ImU32 const rim       = hovered ? borderHover : borderColor;
    ImU32 const drawFg    = (hovered || held) ? fgHover : fgColor;

    if ((fill & IM_COL32_A_MASK) != 0) {
        draw->AddRectFilled(pMin, pMax, fill, rounding);
    }
    if (topSheen) {
        drawTopHighlight(draw, pMin, pMax, rounding, IM_COL32(0xff, 0xff, 0xff, 0x2a));
    }
    if ((rim & IM_COL32_A_MASK) != 0) {
        draw->AddRect(pMin, pMax, rim, rounding, 0, 1.0f);
    }

    if (icon && *icon) {
        float const iconW     = iconVisualWidth(icon);
        float const leadGap   = text.empty() ? 0.0f : iconGap;
        float const labelW    = textWidth(text);
        float const trailGap  = trailingIcon ? iconGap : 0.0f;
        float const groupW    = iconLabelWidth(icon, text, iconGap, trailingIcon);
        float const groupX    = pMin.x + (pMax.x - pMin.x - groupW) * 0.5f;
        bool const  sharesRow = !text.empty() || trailingIcon;
        float const iconX     = !sharesRow ? centeredIconX(icon, pMin.x, pMax.x) : iconDrawX(icon, groupX);
        float const iconY     = sharesRow ? sharedIconBaselineY(pMin.y, pMax.y) : centeredIconY(icon, pMin.y, pMax.y);
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconX, iconY}, drawFg, icon);

        if (!text.empty()) {
            ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
            draw->AddText(
                ImGui::GetFont(),
                ImGui::GetFontSize(),
                {groupX + iconW + leadGap, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
                drawFg,
                text.data(),
                text.data() + text.size()
            );
        }
        if (trailingIcon) {
            float const trailX = groupX + iconW + leadGap + labelW + trailGap;
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(trailingIcon, trailX), iconY}, drawFg, trailingIcon);
        }
    } else if (!text.empty()) {
        ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {pMin.x + (pMax.x - pMin.x - ts.x) * 0.5f, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
            drawFg,
            text.data(),
            text.data() + text.size()
        );
    }
    return clicked;
}

struct CircularIconButtonResult {
    bool clicked;
    bool hovered;
};

CircularIconButtonResult drawCircularIconButton(
    char const* id,
    char const* icon,
    ImVec2      centerLocal,
    float       visualDiameter,
    float       hitSize,
    ImVec2      clampLocalMax,
    bool        allowInput
) {
    float const actualHit = std::max(visualDiameter, hitSize);
    float const hitW      = std::min(actualHit, clampLocalMax.x);
    float const hitH      = std::min(actualHit, clampLocalMax.y);
    float const hitX      = std::clamp(centerLocal.x - hitW * 0.5f, 0.0f, std::max(0.0f, clampLocalMax.x - hitW));
    float const hitY      = std::clamp(centerLocal.y - hitH * 0.5f, 0.0f, std::max(0.0f, clampLocalMax.y - hitH));

    ImVec2 const winPos = ImGui::GetWindowPos();
    ImVec2 const visCenter{winPos.x + centerLocal.x, winPos.y + centerLocal.y};
    float const  visR = visualDiameter * 0.5f;

    ImGui::SetCursorPos({hitX, hitY});
    bool const clicked = ImGui::InvisibleButton(id, {hitW, hitH}) && allowInput;
    bool const hovered = allowInput && ImGui::IsItemHovered();
    bool const held    = allowInput && ImGui::IsItemActive();

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    if (held || hovered) {
        draw->AddCircleFilled(visCenter, visR, held ? kIconActiveFill : kIconHoverFill, 24);
    }
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {
            centeredIconX(icon, visCenter.x - visR, visCenter.x + visR),
            centeredIconY(icon, visCenter.y - visR, visCenter.y + visR),
        },
        (hovered || held) ? theme::kText : theme::kTextDim,
        icon
    );
    return CircularIconButtonResult{clicked, hovered};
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
    float const     x        = std::clamp(buttonMin.x, safeRect.x + 4.0f, std::max(safeRect.x + 4.0f, safeRect.right() - popupW - 4.0f));
    float const     y        = buttonMax.y + popupGap;
    float const     maxH     = std::max(minItemHeight * 2.0f, safeRect.bottom() - y - popupGap);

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
    bool const clicked = ImGui::Selectable(id, false, ImGuiSelectableFlags_None, {ImGui::GetContentRegionAvail().x, itemHeight});
    ImGui::PopStyleColor(2);

    ImVec2 const pMin  = ImGui::GetItemRectMin();
    ImVec2 const pMax  = ImGui::GetItemRectMax();
    float const  padX  = std::round(ImGui::GetFontSize() * 0.45f);
    ImDrawList*  draw  = ImGui::GetWindowDrawList();
    float const  iconY = sharedIconBaselineY(pMin.y, pMax.y);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(icon, pMin.x + padX), iconY}, theme::kTextSecondary, icon);
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {pMin.x + padX + iconVisualWidth(icon) + iconGap, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
        theme::kText,
        text.data(),
        text.data() + text.size()
    );
    return clicked;
}

bool drawSearchField(
    char const*      id,
    std::string_view hint,
    std::string&     value,
    float            width,
    float            height,
    float            rounding
) {
    ImVec2 const pMin    = ImGui::GetCursorScreenPos();
    ImVec2 const pMax{pMin.x + width, pMin.y + height};
    bool const   hovered = ImGui::IsMouseHoveringRect(pMin, pMax);
    ImDrawList*  draw    = ImGui::GetWindowDrawList();

    // Recessed dark trough (#0F1217) that brightens cleanly on hover.
    draw->AddRectFilled(pMin, pMax, hovered ? theme::kInputBgHover : theme::kInputBg, rounding);

    float const iconAreaW  = std::round(height * 0.92f);
    float const clearAreaW = value.empty() ? 0.0f : std::round(height * 0.85f);

    ImGui::InvisibleButton("##search-lead", {iconAreaW, height});
    bool const focusFromIcon = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    float const inputW = std::max(12.0f, width - iconAreaW - clearAreaW - 6.0f);
    std::array<char, 256> buffer{};
    std::copy_n(value.data(), std::min(value.size(), buffer.size() - 1), buffer.data());

    ImGui::SetCursorScreenPos({pMin.x + iconAreaW, pMin.y});
    ImGui::SetNextItemWidth(inputW);
    float const padY = std::max(0.0f, (height - ImGui::GetFontSize()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kText);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, theme::kTextDim);
    if (focusFromIcon) ImGui::SetKeyboardFocusHere();
    std::string const hintStr{hint};
    bool              changed = ImGui::InputTextWithHint(id, hintStr.c_str(), buffer.data(), buffer.size());
    bool const        focused = ImGui::IsItemActive() || ImGui::IsItemFocused();
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    if (changed) {
        value = buffer.data();
    }

    // Subtle focus rim in kAccent when focused/active, delicate kBorderSubtle at rest.
    ImU32 const borderCol = focused ? theme::withAlpha(theme::kAccent, 0xb8)
                                    : (hovered ? theme::kBorder : theme::kBorderSubtle);
    draw->AddRect(pMin, pMax, borderCol, rounding, 0, 1.0f);

    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {centeredIconX(ICON_SEARCH, pMin.x, pMin.x + iconAreaW), centeredIconY(ICON_SEARCH, pMin.y, pMax.y)},
        focused ? theme::kTextSecondary : theme::kTextDim,
        ICON_SEARCH
    );

    if (!value.empty()) {
        ImVec2 const clearMin{pMax.x - clearAreaW, pMin.y};
        ImGui::SetCursorScreenPos(clearMin);
        if (ImGui::InvisibleButton("##search-clear", {clearAreaW, height})) {
            value.clear();
            changed = true;
        }
        bool const clearHovered = ImGui::IsItemHovered();
        if (clearHovered) {
            ImVec2 const cCenter{(clearMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f};
            draw->AddCircleFilled(cCenter, std::round(height * 0.34f), kIconHoverFill, 20);
        }
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {centeredIconX(ICON_CLOSE, clearMin.x, pMax.x), centeredIconY(ICON_CLOSE, pMin.y, pMax.y)},
            clearHovered ? theme::kText : theme::kTextDim,
            ICON_CLOSE
        );
    }
    return changed;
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
    float const padX      = std::round(10.0f * scale);
    float const thumbW    = std::round(64.0f * scale);
    float const thumbH    = std::round(36.0f * scale);
    float const colGap    = std::round(12.0f * scale);
    float const moreVis   = std::round(28.0f * scale);
    float const durW      = std::round(62.0f * scale);
    float const sizeW     = std::round(72.0f * scale);
    float const verW      = std::round(108.0f * scale);
    float const modW      = std::round(118.0f * scale);
    float const minNameW  = std::round(160.0f * scale);

    float const nameX     = padX + thumbW + colGap;
    float const moreRight = rowW - padX;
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
        padX,
        padX,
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

SelectReplayScreen& SelectReplayScreen::getInstance() {
    static SelectReplayScreen instance;
    return instance;
}

std::vector<playback::state::ReplayBrowserEntry> const& SelectReplayScreen::replays() const {
    static std::vector<playback::state::ReplayBrowserEntry> const empty;
    return mState && mState->snapshot ? mState->snapshot->replays : empty;
}

void SelectReplayScreen::submit(playback::state::EditorAction action) const {
    if (mSubmit) (*mSubmit)(std::move(action));
}

void SelectReplayScreen::syncSnapshot() {
    auto const revision = mState && mState->snapshot ? mState->snapshot->revision : 0;
    if (revision == mSnapshotRevision) return;
    mSnapshotRevision        = revision;
    mAutoSelectedForSnapshot = false;
    // Only drop state for replays that left the library so remaining selections stay intact.
    std::unordered_set<std::string_view> present;
    for (auto const& replay : replays()) present.insert(replay.replayId);
    std::erase_if(mSelectedIds, [&](auto const& id) { return !present.contains(id); });
    std::erase_if(mPreviewLoads, [&](auto const& entry) { return !present.contains(entry.first); });
    mSelectionAnchor.reset();
    mShowDeleteDialog = false;
    if (mSelectedIds.empty()) mDetailDrawerOpen = false;
    rebuildVisible();
}

void SelectReplayScreen::rebuildVisible() {
    auto const& items = replays();
    mVisible.clear();
    mVisible.reserve(items.size());
    for (std::size_t index = 0; index < items.size(); ++index) {
        auto const& replay = items[index];
        bool        pass   = replay.matches(mSearch);
        if (pass && mFilter == ReplayFilter::Playable) pass = replay.canOpen;
        if (pass && mFilter == ReplayFilter::Broken) pass = !replay.canOpen;
        if (pass) mVisible.push_back(index);
    }

    auto less = [&](std::size_t leftIndex, std::size_t rightIndex) {
        auto const& left  = items[leftIndex];
        auto const& right = items[rightIndex];
        int         result{};
        switch (mSort) {
        case BrowserSort::ReplayName:
            result = compareText(left.displayName(), right.displayName());
            break;
        case BrowserSort::WorldName:
            result = compareText(left.worldName, right.worldName);
            break;
        case BrowserSort::Duration: {
            auto const leftTicks  = left.totalTicks > 0 ? left.totalTicks : left.durationTicks;
            auto const rightTicks = right.totalTicks > 0 ? right.totalTicks : right.durationTicks;
            result                = leftTicks < rightTicks ? -1 : leftTicks > rightTicks ? 1 : 0;
            break;
        }
        case BrowserSort::FileSize:
            result = left.fileSize < right.fileSize ? -1 : left.fileSize > right.fileSize ? 1 : 0;
            break;
        case BrowserSort::LastModified:
        default:
            result = left.lastModified < right.lastModified ? -1 : left.lastModified > right.lastModified ? 1 : 0;
            break;
        }
        if (result == 0) result = compareText(left.replayId, right.replayId);
        return mDescending ? result > 0 : result < 0;
    };
    std::stable_sort(mVisible.begin(), mVisible.end(), less);
}

void SelectReplayScreen::ensureDefaultSelection(core::ui::LayoutClass layoutClass) {
    bool const isDocked = (layoutClass == core::ui::LayoutClass::Expanded || layoutClass == core::ui::LayoutClass::Studio);
    if (!isDocked || mAutoSelectedForSnapshot || !mSelectedIds.empty() || mVisible.empty()) return;

    auto const& items         = replays();
    std::size_t preferredIdx  = 0;
    for (std::size_t i = 0; i < mVisible.size(); ++i) {
        if (items[mVisible[i]].canOpen) {
            preferredIdx = i;
            break;
        }
    }
    mSelectedIds             = {items[mVisible[preferredIdx]].replayId};
    mSelectionAnchor         = preferredIdx;
    mAutoSelectedForSnapshot = true;
}

void SelectReplayScreen::select(std::string_view replayId, std::size_t visibleIndex, bool toggle, bool range) {
    if (range && mSelectionAnchor && *mSelectionAnchor < mVisible.size()) {
        auto const first = std::min(*mSelectionAnchor, visibleIndex);
        auto const last  = std::max(*mSelectionAnchor, visibleIndex);
        for (auto index = first; index <= last; ++index) mSelectedIds.insert(replays()[mVisible[index]].replayId);
    } else if (toggle) {
        if (!mSelectedIds.erase(std::string(replayId))) mSelectedIds.insert(std::string(replayId));
        mSelectionAnchor = visibleIndex;
    } else {
        mSelectedIds     = {std::string(replayId)};
        mSelectionAnchor = visibleIndex;
    }
}

std::optional<playback::state::ReplayBrowserEntry const*> SelectReplayScreen::selectedReplay() const {
    if (mSelectedIds.size() != 1) return std::nullopt;
    auto const& items = replays();
    auto        it    = std::find_if(items.begin(), items.end(), [&](auto const& replay) {
        return mSelectedIds.contains(replay.replayId);
    });
    return it == items.end() ? std::nullopt : std::optional<playback::state::ReplayBrowserEntry const*>{&*it};
}

void SelectReplayScreen::openSelected() {
    auto replay = selectedReplay();
    if (!replay || !(*replay)->canOpen) return;
    auto action     = makeAction(playback::state::EditorActionType::OpenReplay);
    action.path     = (*replay)->path;
    action.replayId = (*replay)->replayId;
    submit(std::move(action));
}

void SelectReplayScreen::importReplay() {
    if (!ports::platformHost().traits().supportsFilePicker) return;
    playback::utils::requestPickReplayFile([pending = mPendingImport](std::optional<std::filesystem::path> picked) {
        if (!picked) return;
        std::lock_guard lock(pending->mutex);
        pending->path = std::move(*picked);
    });
}

void SelectReplayScreen::handleKeyboardShortcuts(
    core::ui::ListLayoutSolution const& solution,
    core::ui::UiTokens const&           tokens
) {
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (mDetailDrawerOpen
            && (solution.detailPresentation == core::ui::SurfacePresentation::OverlayDrawer
                || solution.detailPresentation == core::ui::SurfacePresentation::SideSheet)) {
            mDetailDrawerOpen = false;
            return;
        }
        submit(makeAction(playback::state::EditorActionType::CloseReplayBrowser));
        return;
    }

    if (!tokens.hasKeyboard || ImGui::GetIO().WantTextInput) return;

    if ((ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        && selectedReplay().has_value()) {
        openSelected();
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) && !mSelectedIds.empty()) {
        mShowDeleteDialog = true;
        return;
    }

    if (mVisible.empty()) return;

    int const cols = (solution.fullBleed || mViewMode == ViewMode::Grid) ? std::max(1, solution.gridColumns) : 1;
    int       delta = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) delta = -1;
    else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) delta = 1;
    else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) delta = -cols;
    else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) delta = cols;

    if (delta != 0) {
        std::size_t current = 0;
        if (mSelectionAnchor && *mSelectionAnchor < mVisible.size()) {
            current = *mSelectionAnchor;
        } else if (auto sel = selectedReplay()) {
            auto const& items = replays();
            for (std::size_t i = 0; i < mVisible.size(); ++i) {
                if (items[mVisible[i]].replayId == (*sel)->replayId) {
                    current = i;
                    break;
                }
            }
        }
        int const nextIdx = std::clamp(static_cast<int>(current) + delta, 0, static_cast<int>(mVisible.size()) - 1);
        auto const next   = static_cast<std::size_t>(nextIdx);
        select(replays()[mVisible[next]].replayId, next, false, false);
    }
}

void SelectReplayScreen::draw(playback::state::ReplayBrowserState const& state, SubmitAction const& submitAction) {
    std::optional<std::filesystem::path> pendingImport;
    {
        std::lock_guard lock(mPendingImport->mutex);
        pendingImport = std::move(mPendingImport->path);
        mPendingImport->path.reset();
    }
    if (!state.visible) {
        mDetailDrawerOpen = false;
        return;
    }
    mState  = &state;
    mSubmit = &submitAction;
    if (pendingImport) {
        auto action = makeAction(playback::state::EditorActionType::ImportReplay);
        action.path = std::move(*pendingImport);
        submit(std::move(action));
    }
    syncSnapshot();
    mAnimator.beginFrame();
    theme::apply();

    auto const& io = ImGui::GetIO();
    auto        dm = playback::editor::ui::currentDisplayMetrics();
    if (dm.framebufferWidth <= 0.0f || dm.framebufferHeight <= 0.0f) {
        dm.framebufferWidth  = io.DisplaySize.x;
        dm.framebufferHeight = io.DisplaySize.y;
    }
    auto const tokens = playback::editor::ui::currentUiTokens();

    if (mSelectedIds.empty()) mDetailDrawerOpen = false;
    auto const resolvedClass = core::ui::resolveLayoutClassWithHysteresis(dm, mLastLayoutClass);
    ensureDefaultSelection(resolvedClass);

    core::ui::ListLayoutInput layoutInput{};
    layoutInput.displayMetrics = dm;
    layoutInput.tokens         = tokens;
    layoutInput.previousClass  = mLastLayoutClass;
    layoutInput.detailOpen     = mDetailDrawerOpen;
    auto const solution        = core::ui::solveListLayout(layoutInput);
    mLastLayoutClass           = solution.layoutClass;

    bool const overlayActive = solution.detailPresentation == core::ui::SurfacePresentation::OverlayDrawer
                            || solution.detailPresentation == core::ui::SurfacePresentation::SideSheet;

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

    // Full-bleed dark obsidian backdrop across the display while interactive chrome stays inside safeRect.
    ImGui::GetWindowDrawList()->AddRectFilled({0.0f, 0.0f}, io.DisplaySize, theme::kSurfaceCanvas);

    handleKeyboardShortcuts(solution, tokens);

    // Delay dimming brief operations so quick deletes do not flash the screen grey.
    mBusyTime           = state.busy() ? mBusyTime + io.DeltaTime : 0.0f;
    float const busyDim = std::clamp((mBusyTime - 0.3f) / 0.2f, 0.0f, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f - (1.0f - ImGui::GetStyle().DisabledAlpha) * busyDim);
    ImGui::BeginDisabled(state.busy());
    ImGui::PopStyleVar();

    mViewTransition = playback::editor::ui::advanceAnimation(mViewTransition, 1.0f, io.DeltaTime);

    drawTopBar(solution, dm, tokens);
    drawContentArea(solution, dm, tokens, overlayActive);
    drawDetailSurface(solution, dm, tokens);

    ImGui::EndDisabled();

    ImGui::SetWindowFontScale(kFontScaleBody);
    drawDeleteDialog();
    drawRenameDialog();

    ImGui::End();
    mState  = nullptr;
    mSubmit = nullptr;
}

void SelectReplayScreen::drawTopBar(
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens
) {
    if (solution.topBarRect.empty()) return;

    float const scale              = uiScaleFor(tokens);
    float const dp                 = dm.effectiveDpi();
    bool const  isCompact          = solution.fullBleed;
    bool const  isMedium           = solution.compactTopBar && !solution.fullBleed;
    bool const  supportsFilePicker = ports::platformHost().traits().supportsFilePicker;

    float const padX        = std::round(isCompact ? (8.0f * dp) : (14.0f * scale));
    float const gap         = std::round(isCompact ? (6.0f * dp) : (8.0f * scale));
    float const btnPadX     = std::round(isCompact ? (10.0f * dp) : (10.0f * scale));
    float const iconGap     = std::round(5.0f * scale);
    float const rounding    = std::round(8.0f * scale);
    float const troughInset = std::max(2.0f, std::round(2.0f * scale));

    float const barW = solution.topBarRect.w;
    float const barH = solution.topBarRect.h;
    // Preserve >= 44dp touch ergonomics while keeping pointer controls sleek (~30-32dp).
    float const desiredH = isCompact ? std::max(44.0f * dp, tokens.controlHeightPx)
                                     : std::max(std::round(30.0f * scale), tokens.controlHeightPx);
    float const controlH = isCompact ? std::min(desiredH, barH)
                                     : std::min(desiredH, std::max(24.0f, barH - std::round(10.0f * scale)));
    float const iconW    = controlH;
    float const ctrlY    = std::floor((barH - controlH) * 0.5f);

    ImGui::SetCursorPos({solution.topBarRect.x, solution.topBarRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kSurfaceBase);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild(
        "##rb-topbar",
        {barW, barH},
        false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const      barPos = ImGui::GetWindowPos();
    ImDrawList* const draw   = ImGui::GetWindowDrawList();
    draw->AddLine({barPos.x, barPos.y + barH - 1.0f}, {barPos.x + barW, barPos.y + barH - 1.0f}, theme::kBorderSubtle, 1.0f);

    std::string const backShort     = "playback.replayBrowser.navigation.backShort"_tr();
    std::string const title         = "playback.replayBrowser.title"_tr();
    std::string const countShort    = std::to_string(mVisible.size());
    std::string const countVerbose  = "playback.replayBrowser.visibleCount"_tr(mVisible.size());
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
    bool showBackLabel    = !isMedium;
    bool showTitle        = true;
    bool showCountBadge   = true;
    bool useVerboseCount  = !isCompact && !isMedium;
    bool showSortLabel    = !isMedium;
    bool showImportLabel  = !isMedium;
    bool showViewSwitcher = !isCompact;
    bool showViewLabels   = !isCompact && !isMedium;
    bool inlineSearch     = true;

    float const desiredSearchW = std::round((isCompact ? 160.0f : (isMedium ? 176.0f : 236.0f)) * scale);
    float const minSearchW     = std::round((isCompact ? 104.0f : 112.0f) * scale);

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
        if (!supportsFilePicker) return 0.0f;
        return showImportLabel ? measureButtonWidth(ICON_EXPORT, importLabelTx, btnPadX, iconGap, iconW) : iconW;
    };

    auto measureViewSegW = [&]() {
        if (!showViewSwitcher) return 0.0f;
        float const innerH = std::max(18.0f, controlH - troughInset * 2.0f);
        if (!showViewLabels) return innerH;
        float const segPadX = std::round(9.0f * scale);
        float const gW      = measureButtonWidth(ICON_GRID, gridLabelTx, segPadX, iconGap, innerH);
        float const lW      = measureButtonWidth(ICON_LIST, listLabelTx, segPadX, iconGap, innerH);
        return std::max(gW, lW);
    };

    auto measureViewTotalW = [&]() {
        return showViewSwitcher ? (measureViewSegW() * 2.0f + troughInset * 2.0f) : 0.0f;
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
        if (supportsFilePicker) add(measureImportW());
        add(iconW); // Settings gear button.
        if (showViewSwitcher) add(measureViewTotalW());
        return w;
    };

    float const usableW = std::max(0.0f, barW - padX * 2.0f);
    auto        fits    = [&](float searchFloor) {
        float const searchNeed = inlineSearch ? (searchFloor + gap) : (iconW + gap);
        return measureLeft() + gap + searchNeed + measureRightFixed() <= usableW;
    };

    if (!fits(minSearchW)) useVerboseCount = false;
    if (!fits(minSearchW)) showViewLabels = false;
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
    if (styledButton(
            "##rb-back",
            ICON_BACK,
            showBackLabel ? std::string_view{backShort} : std::string_view{},
            {backW, controlH},
            ActionButtonTone::Ghost,
            rounding,
            iconGap
        )) {
        submit(makeAction(playback::state::EditorActionType::CloseReplayBrowser));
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
        std::string_view const badgeText = useVerboseCount ? std::string_view{countVerbose} : std::string_view{countShort};
        ImVec2 const           badgeSize = useVerboseCount ? countFullSize : countShortSize;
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

    // Right group strictly clamped inside [x + gap, barW - padX].
    float const sortW      = measureSortW();
    float const importW    = measureImportW();
    float const viewSegW   = measureViewSegW();
    float const viewW      = measureViewTotalW();
    float const rightFixed = measureRightFixed();
    float const availRight = std::max(0.0f, barW - padX - (x + gap));
    float const searchW    = inlineSearch ? std::clamp(availRight - rightFixed - gap, 0.0f, desiredSearchW) : iconW;
    float const totalRight = (searchW > 0.0f ? (searchW + gap) : 0.0f) + rightFixed;
    float       rx         = std::max(x + gap, barW - padX - totalRight);

    if (inlineSearch && searchW >= 48.0f) {
        ImGui::SetCursorPos({rx, ctrlY});
        if (drawSearchField("##rb-search", searchHint, mSearch, searchW, controlH, rounding)) {
            rebuildVisible();
        }
        rx += searchW + gap;
    } else {
        ImGui::SetCursorPos({rx, ctrlY});
        bool const searchClicked = styledButton(
            "##rb-search-btn",
            ICON_SEARCH,
            {},
            {iconW, controlH},
            ActionButtonTone::Ghost,
            rounding,
            iconGap
        );
        ImVec2 const sMin = ImGui::GetItemRectMin();
        ImVec2 const sMax = ImGui::GetItemRectMax();
        if (!mSearch.empty()) {
            drawActivityDot(draw, sMax, sMin.y, scale, theme::kSurfaceBase);
        }
        if (searchClicked) ImGui::OpenPopup("##rb-search-popup");
        tooltip(searchHint.c_str());
        if (beginAnchoredPopup("##rb-search-popup", sMin, sMax, solution.safeRect, std::round(220.0f * scale), controlH)) {
            float const popW = ImGui::GetContentRegionAvail().x;
            if (drawSearchField("##rb-search-pop-input", searchHint, mSearch, popW, controlH, rounding)) {
                rebuildVisible();
            }
            ImGui::EndPopup();
        }
        rx += iconW + gap;
    }

    // Borderless ghost Sort & Filter button with luminous indicator dot when non-default.
    ImGui::SetCursorPos({rx, ctrlY});
    std::string_view const sortBtnLabel =
        showSortLabel ? (isCompact ? std::string_view{filterLabelTx} : std::string_view{sortFilterTx})
                      : std::string_view{};
    char const* const sortTrail   = (showSortLabel && !isCompact) ? ICON_CHEVRON_DOWN : nullptr;
    bool const        sortClicked = styledButton(
        "##rb-sort",
        ICON_SORT,
        sortBtnLabel,
        {sortW, controlH},
        ActionButtonTone::Ghost,
        rounding,
        iconGap,
        sortTrail
    );
    ImVec2 const sortMin        = ImGui::GetItemRectMin();
    ImVec2 const sortMax        = ImGui::GetItemRectMax();
    bool const   hasCustomQuery = mFilter != ReplayFilter::All || mSort != BrowserSort::LastModified || !mDescending;
    if (hasCustomQuery) {
        drawActivityDot(draw, sortMax, sortMin.y, scale, theme::kSurfaceBase);
    }
    if (sortClicked) ImGui::OpenPopup("##rb-sort-menu");
    tooltip(sortFilterTx.c_str());
    float const popItemH = tokens.isTouch() ? std::max(44.0f * dp, tokens.minHitSizePx) : std::round(28.0f * scale);
    if (beginAnchoredPopup("##rb-sort-menu", sortMin, sortMax, solution.safeRect, std::round(190.0f * scale), popItemH)) {
        ImGui::TextDisabled("%s", filterLabelTx.c_str());
        for (auto filter : {ReplayFilter::All, ReplayFilter::Playable, ReplayFilter::Broken}) {
            if (ImGui::MenuItem(filterLabel(filter).c_str(), nullptr, mFilter == filter)) {
                mFilter = filter;
                rebuildVisible();
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("%s", sortLabelTx.c_str());
        for (auto sort :
             {BrowserSort::LastModified,
              BrowserSort::ReplayName,
              BrowserSort::WorldName,
              BrowserSort::Duration,
              BrowserSort::FileSize}) {
            if (ImGui::MenuItem(sortLabel(sort).c_str(), nullptr, mSort == sort)) {
                mSort = sort;
                rebuildVisible();
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("playback.replayBrowser.sort.ascending"_tr().c_str(), nullptr, !mDescending)) {
            mDescending = false;
            rebuildVisible();
        }
        if (ImGui::MenuItem("playback.replayBrowser.sort.descending"_tr().c_str(), nullptr, mDescending)) {
            mDescending = true;
            rebuildVisible();
        }
        ImGui::EndPopup();
    }
    rx += sortW + gap;

    if (supportsFilePicker) {
        ImGui::SetCursorPos({rx, ctrlY});
        if (styledButton(
                "##rb-import",
                ICON_EXPORT,
                showImportLabel ? std::string_view{importLabelTx} : std::string_view{},
                {importW, controlH},
                ActionButtonTone::Ghost,
                rounding,
                iconGap
            )) {
            importReplay();
        }
        tooltip("playback.replayBrowser.navigation.importTooltip"_tr().c_str());
        rx += importW + gap;
    }

    // Borderless ghost Settings gear button + popup.
    ImGui::SetCursorPos({rx, ctrlY});
    bool const settingsClicked =
        styledButton("##rb-settings", ICON_SETTINGS, {}, {iconW, controlH}, ActionButtonTone::Ghost, rounding, iconGap);
    ImVec2 const setMin = ImGui::GetItemRectMin();
    ImVec2 const setMax = ImGui::GetItemRectMax();
    if (settingsClicked) ImGui::OpenPopup("##rb-settings-menu");
    tooltip("playback.replayBrowser.navigation.settings"_tr().c_str());
    std::string const disablePacksLabel = "playback.replayBrowser.navigation.disableServerResourcePacks"_tr();
    float const       settingsMinW      = std::max(
        std::round(220.0f * scale),
        std::ceil(
            textWidth(disablePacksLabel) + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
            + ImGui::GetStyle().WindowPadding.x * 2.0f + 16.0f
        )
    );
    if (beginAnchoredPopup("##rb-settings-menu", setMin, setMax, solution.safeRect, settingsMinW, popItemH)) {
        std::string const refreshLabel = "playback.replayBrowser.navigation.refresh"_tr();
        if (popupIconMenuItem("##rb-refresh", ICON_REFRESH, refreshLabel, popItemH, iconGap)) {
            submit(makeAction(playback::state::EditorActionType::RefreshReplayBrowser));
        }
        ImGui::Separator();
        bool disabled = ports::platformHost().config().replay.disableServerResourcePacks;
        if (ImGui::Checkbox(disablePacksLabel.c_str(), &disabled)) {
            ports::platformHost().config().replay.disableServerResourcePacks = disabled;
            auto action  = makeAction(playback::state::EditorActionType::SetDisableServerResourcePacks);
            action.value = disabled;
            submit(std::move(action));
        }
        tooltip("playback.replayBrowser.navigation.disableServerResourcePacksHint"_tr().c_str());
        ImGui::Separator();
        ImGui::TextDisabled("%s", "playback.recordControls.indicatorPosition"_tr().c_str());
        using IndicatorPos    = configuration::RecordingIndicatorPosition;
        auto const currentPos = screen::recordingIndicatorPosition();
        std::array const indicatorOptions{
            std::pair{IndicatorPos::TopRight, "playback.recordControls.indicatorTopRight"_tr()},
            std::pair{IndicatorPos::TopLeft,  "playback.recordControls.indicatorTopLeft"_tr() },
            std::pair{IndicatorPos::Hidden,   "playback.recordControls.indicatorHidden"_tr()  },
        };
        for (auto const& [pos, label] : indicatorOptions) {
            if (ImGui::MenuItem(label.c_str(), nullptr, currentPos == pos)) {
                screen::setRecordingIndicatorPosition(pos);
                playback::state::saveRecordingIndicatorPreference(pos);
            }
        }
        ImGui::EndPopup();
    }
    rx += iconW + gap;

    // Recessed segmented trough [Grid | List] switcher.
    if (showViewSwitcher && viewW > 0.0f) {
        ImVec2 const troughMin{barPos.x + rx, barPos.y + ctrlY};
        ImVec2 const troughMax{troughMin.x + viewW, troughMin.y + controlH};
        float const  innerH = std::max(18.0f, controlH - troughInset * 2.0f);
        float const  innerR = std::max(4.0f, rounding - troughInset);

        draw->AddRectFilled(troughMin, troughMax, theme::kInputBg, rounding);
        draw->AddRect(troughMin, troughMax, theme::kBorderSubtle, rounding, 0, 1.0f);

        auto drawSeg = [&](char const* segId, char const* icon, std::string_view label, float localX, bool active) {
            ImGui::SetCursorPos({localX, ctrlY + troughInset});
            bool const   clicked = ImGui::InvisibleButton(segId, {viewSegW, innerH});
            bool const   hovered = ImGui::IsItemHovered();
            ImVec2 const pMin    = ImGui::GetItemRectMin();
            ImVec2 const pMax    = ImGui::GetItemRectMax();

            if (active) {
                draw->AddRectFilled(pMin, pMax, kSurfaceSegmentActive, innerR);
                drawTopHighlight(draw, pMin, pMax, innerR, theme::kTopHighlight);
                draw->AddRect(pMin, pMax, theme::kBorder, innerR, 0, 1.0f);
            } else if (hovered) {
                draw->AddRectFilled(pMin, pMax, IM_COL32(0xff, 0xff, 0xff, 0x0a), innerR);
            }

            ImU32 const fg = active ? theme::kText : (hovered ? theme::kTextSecondary : theme::kTextDim);
            if (showViewLabels && !label.empty()) {
                float const groupW = iconLabelWidth(icon, label, iconGap);
                float const gx     = pMin.x + (pMax.x - pMin.x - groupW) * 0.5f;
                float const iy     = sharedIconBaselineY(pMin.y, pMax.y);
                draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(icon, gx), iy}, fg, icon);
                ImVec2 const ts = ImGui::CalcTextSize(label.data(), label.data() + label.size());
                draw->AddText(
                    ImGui::GetFont(),
                    ImGui::GetFontSize(),
                    {gx + iconVisualWidth(icon) + iconGap, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
                    fg,
                    label.data(),
                    label.data() + label.size()
                );
            } else {
                draw->AddText(
                    ImGui::GetFont(),
                    ImGui::GetFontSize(),
                    {centeredIconX(icon, pMin.x, pMax.x), centeredIconY(icon, pMin.y, pMax.y)},
                    fg,
                    icon
                );
            }
            return clicked;
        };

        if (drawSeg("##rb-view-grid", ICON_GRID, gridLabelTx, rx + troughInset, mViewMode == ViewMode::Grid)) {
            if (mViewMode != ViewMode::Grid) {
                mViewMode       = ViewMode::Grid;
                mViewTransition = 0.0f;
            }
        }
        tooltip("playback.replayBrowser.navigation.switchToOverview"_tr().c_str());

        if (drawSeg("##rb-view-list", ICON_LIST, listLabelTx, rx + troughInset + viewSegW, mViewMode == ViewMode::Details)) {
            if (mViewMode != ViewMode::Details) {
                mViewMode       = ViewMode::Details;
                mViewTransition = 0.0f;
            }
        }
        tooltip(listLabelTx.c_str());
    }

    ImGui::EndChild();
}

void SelectReplayScreen::drawContentArea(
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens,
    bool                                overlayActive
) {
    if (solution.gridRect.empty()) return;

    float const scale      = uiScaleFor(tokens);
    bool const  showFooter = !solution.fullBleed;
    float const footerH    = showFooter ? std::round(30.0f * scale) : 0.0f;
    float const bodyH      = std::max(0.0f, solution.gridRect.h - footerH);

    ImGui::SetCursorPos({solution.gridRect.x, solution.gridRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kSurfaceCanvas);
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

    if (mVisible.empty()) {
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

        ImGui::SetCursorPos({std::max(0.0f, (availW - labelSz.x) * 0.5f), centerY + iconSz.y + std::round(10.0f * scale)});
        ImGui::TextDisabled("%s", emptyLabel.c_str());

        if (ports::platformHost().traits().supportsFilePicker && mSearch.empty() && mFilter == ReplayFilter::All) {
            std::string const importFirst = "playback.replayBrowser.importFirst"_tr();
            float const       btnH        = tokens.isTouch() ? std::max(44.0f * dm.effectiveDpi(), tokens.controlHeightPx)
                                                             : std::round(34.0f * scale);
            float const       btnW        = measureButtonWidth(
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
            if (styledButton(
                    "##rb-import-first",
                    ICON_EXPORT,
                    importFirst,
                    {btnW, btnH},
                    ActionButtonTone::Primary,
                    std::round(8.0f * scale),
                    std::round(6.0f * scale)
                )) {
                importReplay();
            }
        }
    } else if (solution.fullBleed || mViewMode == ViewMode::Grid) {
        drawGrid(solution, dm, tokens, overlayActive);
    } else {
        drawList(solution, dm, tokens, overlayActive);
    }

    // Clicking empty grid canvas clears selection on desktop (and closes overlay drawer on Medium).
    if (!overlayActive && !mSelectedIds.empty() && ImGui::IsWindowHovered()
        && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        mSelectedIds.clear();
        mSelectionAnchor.reset();
        mDetailDrawerOpen = false;
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(); // Alpha

    // Clean minimal desktop footer: hoverable path on left, muted stats on right.
    if (showFooter && footerH > 0.0f) {
        ImGui::SetCursorPos({0.0f, bodyH});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kSurfaceBase);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::BeginChild(
            "##rb-footer",
            {solution.gridRect.w, footerH},
            false,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
        );
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleMeta);

        ImVec2 const fPos  = ImGui::GetWindowPos();
        float const  fPadX = std::round(14.0f * scale);
        ImGui::GetWindowDrawList()->AddLine(fPos, {fPos.x + solution.gridRect.w, fPos.y}, theme::kBorderSubtle, 1.0f);

        std::uintmax_t totalBytes{};
        auto const&    items = replays();
        for (std::size_t idx : mVisible) totalBytes += items[idx].fileSize;
        std::string const summaryText = formatSize(totalBytes) + " · " + sortLabel(mSort);
        float const       summaryW    = textWidth(summaryText);
        float const       summaryX    = std::max(fPos.x + fPadX, fPos.x + solution.gridRect.w - fPadX - summaryW);
        float const       textY       = fPos.y + (footerH - ImGui::GetFontSize()) * 0.5f;

        bool const        supportsReveal = ports::platformHost().traits().supportsRevealPath;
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
            pathHovered            = ImGui::IsItemHovered();
            if (supportsReveal) {
                if (pathHovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (pathClicked) playback::utils::revealInExplorer(replaysDir);
                tooltip("playback.replayBrowser.action.showInFolder"_tr().c_str());
            } else if (pathHovered && tokens.enableHoverTooltips) {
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

void SelectReplayScreen::drawGrid(
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens,
    bool                                overlayActive
) {
    float const scale   = uiScaleFor(tokens);
    float const dp      = dm.effectiveDpi();
    float const padX    = std::round(solution.fullBleed ? (8.0f * dp) : (14.0f * scale));
    float const padY    = std::round(solution.fullBleed ? (8.0f * dp) : (14.0f * scale));
    float const gap     = solution.cardGapPx;
    int const   columns = std::max(1, solution.gridColumns);

    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);
    float const cardW  = std::max(120.0f, std::floor((availW - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns)));

    float const baseFont = ImGui::GetFontSize();
    float const thumbH   = std::round(cardW * 9.0f / 16.0f);
    float const footPadY = std::round(solution.fullBleed ? (9.0f * dp) : (10.0f * scale));
    float const lineGap  = std::round(4.0f * scale);
    float const titleH   = std::ceil(baseFont * kFontScaleCardTitle);
    float const metaH    = std::ceil(baseFont * kFontScaleMeta);
    float const footerH  = footPadY * 2.0f + titleH + lineGap + metaH;
    float const cardH    = thumbH + footerH;

    int const   rowCount  = static_cast<int>((mVisible.size() + static_cast<std::size_t>(columns) - 1) / static_cast<std::size_t>(columns));
    float const rowStride = cardH + gap;

    ImGui::SetCursorPos({padX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {gap, gap});

    auto const&      items = replays();
    ImGuiListClipper clipper;
    clipper.Begin(rowCount, rowStride);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            ImGui::SetCursorPosX(padX);
            for (int col = 0; col < columns; ++col) {
                std::size_t const visibleIdx = static_cast<std::size_t>(row * columns + col);
                if (visibleIdx >= mVisible.size()) break;
                if (col > 0) ImGui::SameLine(0.0f, gap);
                drawCard(items[mVisible[visibleIdx]], visibleIdx, cardW, solution, dm, tokens, overlayActive);
            }
        }
    }
    ImGui::Dummy({0.0f, padY});
    ImGui::PopStyleVar();
}

void SelectReplayScreen::drawCard(
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width,
    core::ui::ListLayoutSolution const&        solution,
    core::ui::DisplayMetrics const&            dm,
    core::ui::UiTokens const&                  tokens,
    bool                                       overlayActive
) {
    float const scale     = uiScaleFor(tokens);
    float const dp        = dm.effectiveDpi();
    bool const  selected  = mSelectedIds.contains(replay.replayId);
    bool const  touchLike = tokens.isTouch() || solution.fullBleed;
    float const rounding  = std::round(theme::kCardRounding * scale);
    float const baseFont  = ImGui::GetFontSize();
    float const thumbH    = std::round(width * 9.0f / 16.0f);
    float const footPadX  = std::round(solution.fullBleed ? (11.0f * dp) : (12.0f * scale));
    float const footPadY  = std::round(solution.fullBleed ? (9.0f * dp) : (10.0f * scale));
    float const lineGap   = std::round(4.0f * scale);
    float const titleH    = std::ceil(baseFont * kFontScaleCardTitle);
    float const metaH     = std::ceil(baseFont * kFontScaleMeta);
    float const footerH   = footPadY * 2.0f + titleH + lineGap + metaH;
    float const height    = thumbH + footerH;

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmt = mAnimator.animate("card-sel", replay.replayId, selected ? 1.0f : 0.0f, true);

    // Draw soft outer accent glow in the parent scroll draw list so it is never clipped by the card child.
    if (selectedAmt > 0.01f) {
        ImVec2 const      outerMin   = ImGui::GetCursorScreenPos();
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
    ImGui::BeginChild("##card", {width, height}, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    ImVec2 const cardMin = ImGui::GetWindowPos();
    ImVec2 const cardMax{cardMin.x + width, cardMin.y + height};
    bool const   cardHovered = !overlayActive && ImGui::IsMouseHoveringRect(cardMin, cardMax)
                            && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    float const hoverAmt = mAnimator.animate("card-hov", replay.replayId, cardHovered ? 1.0f : 0.0f, true);

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    ImU32 const baseFill   = playback::editor::ui::lerpColor(kSurfaceCard, kSurfaceCardHover, hoverAmt);
    ImU32 const cardFill   = playback::editor::ui::lerpColor(baseFill, kSurfaceCardSelected, selectedAmt);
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
    float const playVis =
        (replay.canOpen && !touchLike)
            ? mAnimator.animate("card-play", replay.replayId, cardHovered ? 1.0f : 0.0f, true)
            : 0.0f;
    ImVec2 const playCenter{(thumbMin.x + thumbMax.x) * 0.5f, (thumbMin.y + thumbMax.y) * 0.5f};
    float const  playRadius = std::clamp(thumbH * 0.17f, 15.0f * scale, 21.0f * scale);

    // Full-card hit area with overlap allowed so foreground overflow button takes priority cleanly.
    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##card-hit", {width, height});
    bool const cardDoubleClicked =
        !overlayActive && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && ImGui::IsItemHovered();
    bool const cardLeftClicked  = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Left);
    bool const cardRightClicked = !overlayActive && ImGui::IsItemClicked(ImGuiMouseButton_Right);

    if (cardRightClicked && !touchLike) {
        if (!selected) select(replay.replayId, visibleIndex, false, false);
    }
    if (!touchLike) {
        drawItemContextMenu("##card-ctx", replay, solution.safeRect);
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
    float const footerTop    = thumbH;
    float const contentLocalY = footerTop + std::floor((footerH - (titleH + lineGap + metaH)) * 0.5f);
    float const moreVisSize  = std::round(28.0f * scale);
    float const moreHitSize  = (touchLike || solution.showExplicitCardOverflow)
                                 ? std::max(42.0f * dp, tokens.minHitSizePx)
                                 : moreVisSize;
    float const moreCenterX  = width - footPadX - moreVisSize * 0.5f + std::round(4.0f * scale);
    float const moreCenterY  = contentLocalY + titleH * 0.5f;

    auto const moreBtn = drawCircularIconButton(
        "##card-more",
        ICON_MORE,
        {moreCenterX, moreCenterY},
        moreVisSize,
        moreHitSize,
        {width, height},
        !overlayActive
    );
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
        if (touchLike || solution.showExplicitCardOverflow) {
            select(replay.replayId, visibleIndex, false, false);
            mDetailDrawerOpen = true;
        } else {
            if (!selected) select(replay.replayId, visibleIndex, false, false);
            ImGui::OpenPopup("##card-ctx");
        }
    } else if (!moreBtn.hovered && cardDoubleClicked && !touchLike) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (!moreBtn.hovered && cardLeftClicked) {
        if (touchLike) {
            select(replay.replayId, visibleIndex, false, false);
            mDetailDrawerOpen = true;
        } else {
            auto const& io = ImGui::GetIO();
            select(replay.replayId, visibleIndex, io.KeyCtrl, io.KeyShift);
            if (solution.layoutClass == core::ui::LayoutClass::Medium && !io.KeyCtrl && !io.KeyShift) {
                mDetailDrawerOpen = true;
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
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens,
    bool                                overlayActive
) {
    float const scale      = uiScaleFor(tokens);
    float const dp         = dm.effectiveDpi();
    float const padX       = std::round(14.0f * scale);
    float const padY       = std::round(8.0f * scale);
    float const rowH       = tokens.isTouch() ? std::max(62.0f * dp, std::round(62.0f * scale))
                                              : std::round(56.0f * scale);
    float const rowW       = std::max(120.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);
    auto const  cols       = computeListColumns(rowW, scale);
    bool const  showHeader = rowW >= 520.0f * scale;

    ImGui::SetCursorPos({padX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});

    // Subtle table column header strip on Medium / Expanded / Studio.
    if (showHeader) {
        float const headerH = std::round(26.0f * scale);
        ImVec2 const hMin   = ImGui::GetCursorScreenPos();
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

    auto const&      items = replays();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(mVisible.size()), rowH);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            auto const visibleIdx = static_cast<std::size_t>(i);
            ImGui::SetCursorPosX(padX);
            drawListRow(items[mVisible[visibleIdx]], visibleIdx, rowW, rowH, solution, dm, tokens, overlayActive);
        }
    }
    ImGui::Dummy({0.0f, padY});
    ImGui::PopStyleVar();
}

void SelectReplayScreen::drawListRow(
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width,
    float                                      rowHeight,
    core::ui::ListLayoutSolution const&        solution,
    core::ui::DisplayMetrics const&            dm,
    core::ui::UiTokens const&                  tokens,
    bool                                       overlayActive
) {
    float const scale     = uiScaleFor(tokens);
    float const dp        = dm.effectiveDpi();
    bool const  selected  = mSelectedIds.contains(replay.replayId);
    bool const  touchLike = tokens.isTouch() || solution.fullBleed;
    float const rounding  = std::round(6.0f * scale);
    auto const  cols      = computeListColumns(width, scale);

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmt = mAnimator.animate("row-sel", replay.replayId, selected ? 1.0f : 0.0f, true);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::BeginChild("##list-row", {width, rowHeight}, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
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
        ImU32 const rowFill   = selectedAmt > 0.01f ? playback::editor::ui::lerpColor(hoverFill, selFill, selectedAmt) : hoverFill;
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

    // Left 64x36dp rounded 16:9 thumbnail.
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
        if (!selected) select(replay.replayId, visibleIndex, false, false);
    }
    drawItemContextMenu("##row-ctx", replay, solution.safeRect);

    // Trailing quiet borderless [⋮] button.
    float const moreHitSize = touchLike ? std::max(42.0f * dp, tokens.minHitSizePx) : cols.moreVisualSize;
    auto const  moreBtn     = drawCircularIconButton(
        "##row-more",
        ICON_MORE,
        {cols.moreCenterX, rowHeight * 0.5f},
        cols.moreVisualSize,
        moreHitSize,
        {width, rowHeight},
        !overlayActive
    );

    if (moreBtn.clicked) {
        if (touchLike) {
            select(replay.replayId, visibleIndex, false, false);
            mDetailDrawerOpen = true;
        } else {
            if (!selected) select(replay.replayId, visibleIndex, false, false);
            ImGui::OpenPopup("##row-ctx");
        }
    } else if (!moreBtn.hovered && dblClick) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (!moreBtn.hovered && lClick) {
        auto const& io = ImGui::GetIO();
        select(replay.replayId, visibleIndex, io.KeyCtrl, io.KeyShift);
        if (solution.layoutClass == core::ui::LayoutClass::Medium && !io.KeyCtrl && !io.KeyShift) {
            mDetailDrawerOpen = true;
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
        drawEllipsizedText(trimView(replay.worldName), {nameLeft, blockTop + titleH + gapY + textOpticalOffsetY()}, nameRight, theme::kTextDim);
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
    char const*                                popupId,
    playback::state::ReplayBrowserEntry const& replay,
    core::ui::RectF const&
) {
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::kSurfaceRaised);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    bool const open = ImGui::BeginPopupContextItem(popupId);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    if (!open) return;

    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::BeginDisabled(!replay.canOpen);
    if (ImGui::MenuItem("playback.replayBrowser.action.openEditor"_tr().c_str())) openSelected();
    if (ImGui::MenuItem("playback.replayBrowser.action.rename"_tr().c_str())) openRenameDialog();
    ImGui::EndDisabled();
    ImGui::Separator();
    if (ImGui::MenuItem("playback.replayBrowser.action.copyPath"_tr().c_str())) {
        ImGui::SetClipboardText(replay.path.string().c_str());
    }
    if (ports::platformHost().traits().supportsRevealPath
        && ImGui::MenuItem("playback.replayBrowser.action.showInFolder"_tr().c_str())) {
        auto action     = makeAction(playback::state::EditorActionType::ShowReplayInFolder);
        action.replayId = replay.replayId;
        submit(std::move(action));
    }
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDangerText);
    if (ImGui::MenuItem("playback.replayBrowser.action.delete"_tr().c_str())) mShowDeleteDialog = true;
    ImGui::PopStyleColor();
    ImGui::EndPopup();
}

void SelectReplayScreen::drawDetailSurface(
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens
) {
    using playback::core::ui::SurfacePresentation;
    if (solution.detailPresentation == SurfacePresentation::Hidden || solution.detailRect.empty()) return;

    bool const isDocked    = solution.detailPresentation == SurfacePresentation::DockedPane;
    bool const isSideSheet = solution.detailPresentation == SurfacePresentation::SideSheet;
    bool const isOverlay   = !isDocked;
    float const scale      = uiScaleFor(tokens);
    float const dp         = dm.effectiveDpi();

    // For OverlayDrawer and SideSheet, dim the uncovered left grid area and close on tap/click outside.
    if (isOverlay) {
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
                mDetailDrawerOpen = false;
            }
            ImGui::EndChild();
        }

        // Subtle multi-pass left drop shadow cast by the elevated overlay/sheet onto the canvas.
        ImDrawList* const parentDraw = ImGui::GetWindowDrawList();
        ImVec2 const      winOrigin  = ImGui::GetWindowPos();
        float const       edgeX      = winOrigin.x + solution.detailRect.x;
        float const       topY       = winOrigin.y + solution.detailRect.y;
        float const       botY       = topY + solution.detailRect.h;
        float const       unit       = isSideSheet ? dp : scale;
        constexpr std::array<std::pair<float, int>, 4> shadowPasses{{
            std::pair{4.0f,  0x26},
            std::pair{10.0f, 0x16},
            std::pair{18.0f, 0x0c},
            std::pair{28.0f, 0x05},
        }};
        for (auto const& [spread, alpha] : shadowPasses) {
            float const w = std::round(spread * unit);
            parentDraw->AddRectFilledMultiColor(
                {edgeX - w, topY},
                {edgeX, botY},
                IM_COL32(0x00, 0x00, 0x00, 0x00),
                IM_COL32(0x00, 0x00, 0x00, alpha),
                IM_COL32(0x00, 0x00, 0x00, alpha),
                IM_COL32(0x00, 0x00, 0x00, 0x00)
            );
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

    if (isSideSheet) {
        float const sheetRounding = std::round(12.0f * dp);
        draw->AddRectFilled(pMin, pMax, kSurfaceOverlaySheet, sheetRounding, ImDrawFlags_RoundCornersLeft);
        draw->AddRect(pMin, pMax, theme::kBorder, sheetRounding, ImDrawFlags_RoundCornersLeft, 1.0f);
    } else if (isOverlay) {
        draw->AddRectFilled(pMin, pMax, kSurfaceOverlaySheet);
        draw->AddLine(pMin, {pMin.x, pMax.y}, theme::kBorder, 1.0f);
    } else {
        draw->AddRectFilled(pMin, pMax, theme::kSurfaceBase);
        draw->AddLine(pMin, {pMin.x, pMax.y}, theme::kBorderSubtle, 1.0f);
    }

    // Header row shared by all 3 presentations.
    float const padX       = std::round(isSideSheet ? (12.0f * dp) : (16.0f * scale));
    float const closeVisSz = std::round(isSideSheet ? (30.0f * dp) : (28.0f * scale));
    float const closeHitSz = isSideSheet ? std::max(44.0f * dp, tokens.minHitSizePx) : closeVisSz;
    float const headerH    = isSideSheet ? std::round(44.0f * dp) : std::round(42.0f * scale);

    auto const  singleSel = selectedReplay();
    std::string headerTitle;
    if (isSideSheet && singleSel) {
        headerTitle = (*singleSel)->displayName();
    } else {
        headerTitle = "playback.replayBrowser.detailTitle"_tr();
    }

    float const titleLeft  = pMin.x + padX;
    float       titleRight = pMax.x - padX;
    if (isOverlay) {
        float const closeCenterX = solution.detailRect.w - padX - closeVisSz * 0.5f + std::round(4.0f * scale);
        float const closeCenterY = headerH * 0.5f;
        auto const  closeBtn     = drawCircularIconButton(
            "##rb-detail-close",
            ICON_CLOSE,
            {closeCenterX, closeCenterY},
            closeVisSz,
            closeHitSz,
            {solution.detailRect.w, headerH},
            true
        );
        if (closeBtn.clicked) mDetailDrawerOpen = false;
        titleRight = pMin.x + (closeCenterX - closeVisSz * 0.5f) - std::round(8.0f * scale);
    }

    ImGui::SetWindowFontScale(isSideSheet ? kFontScaleCardTitle : kFontScaleBody);
    drawEllipsizedText(
        headerTitle,
        {titleLeft, pMin.y + (headerH - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY()},
        titleRight,
        theme::kText
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    draw->AddLine({pMin.x, pMin.y + headerH}, {pMax.x, pMin.y + headerH}, theme::kBorderSubtle, 1.0f);

    // Mount the single shared detail content view below the header.
    float const bodyH = std::max(0.0f, solution.detailRect.h - headerH);
    ImGui::SetCursorPos({0.0f, headerH});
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

    drawDetailContent(solution, dm, tokens, isSideSheet);

    ImGui::EndChild();
    ImGui::EndChild();
}

void SelectReplayScreen::drawDetailContent(
    core::ui::ListLayoutSolution const&,
    core::ui::DisplayMetrics const& dm,
    core::ui::UiTokens const&       tokens,
    bool                            isSideSheet
) {
    float const scale   = uiScaleFor(tokens);
    float const dp      = dm.effectiveDpi();
    float const panelW  = ImGui::GetWindowWidth();
    float const panelH  = ImGui::GetWindowHeight();
    float const padX    = std::round(isSideSheet ? (12.0f * dp) : (16.0f * scale));
    float const padY    = std::round(isSideSheet ? (10.0f * dp) : (14.0f * scale));
    float const innerW  = std::max(1.0f, panelW - padX * 2.0f);
    float const btnR    = std::round(8.0f * scale);
    float const iconGap = std::round(6.0f * scale);

    // Multi-selection summary state (de-boxed, calm hairline presentation).
    if (mSelectedIds.size() > 1) {
        std::uintmax_t selectedBytes{};
        for (auto const& item : replays()) {
            if (mSelectedIds.contains(item.replayId)) selectedBytes += item.fileSize;
        }
        std::string const countText = "playback.replayBrowser.selectedCount"_tr(mSelectedIds.size());
        std::string const sizeText  = formatSize(selectedBytes);

        ImVec2 const origin = ImGui::GetWindowPos();
        ImDrawList*  draw   = ImGui::GetWindowDrawList();
        float        y      = padY;

        ImGui::SetWindowFontScale(kFontScaleDetailTitle);
        drawEllipsizedText(countText, {origin.x + padX, origin.y + y}, origin.x + padX + innerW, theme::kText);
        y += ImGui::GetFontSize() + std::round(6.0f * scale);

        ImGui::SetWindowFontScale(kFontScaleMeta);
        drawEllipsizedText(sizeText, {origin.x + padX, origin.y + y}, origin.x + padX + innerW, theme::kTextDim);
        y += ImGui::GetFontSize() + std::round(14.0f * scale);
        ImGui::SetWindowFontScale(kFontScaleBody);

        draw->AddLine({origin.x + padX, origin.y + y}, {origin.x + padX + innerW, origin.y + y}, theme::kBorderSubtle, 1.0f);
        y += std::round(14.0f * scale);

        float const delBtnH = isSideSheet ? std::max(44.0f * dp, tokens.minHitSizePx) : std::round(36.0f * scale);
        ImGui::SetCursorPos({padX, y});
        std::string const delLabel = "playback.replayBrowser.action.deleteSelected"_tr(mSelectedIds.size());
        if (styledButton("##rb-del-multi", ICON_DELETE, delLabel, {innerW, delBtnH}, ActionButtonTone::Danger, btnR, iconGap)) {
            mShowDeleteDialog = true;
        }
        return;
    }

    auto const selectedOpt = selectedReplay();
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

        ImGui::SetCursorPos({std::max(0.0f, (panelW - hintSz.x) * 0.5f), topY + iconSz.y + std::round(10.0f * scale)});
        ImGui::TextDisabled("%s", hint.c_str());
        return;
    }

    auto const& replay         = **selectedOpt;
    bool const  supportsReveal = ports::platformHost().traits().supportsRevealPath;

    // Reserve pinned bottom action stack so primary/secondary actions stay accessible at all heights.
    float const actPadY     = std::round(isSideSheet ? (8.0f * dp) : (12.0f * scale));
    float const primaryH    = isSideSheet ? std::max(44.0f * dp, tokens.minHitSizePx) : std::round(38.0f * scale);
    float const secondaryH  = isSideSheet ? std::max(40.0f * dp, tokens.minHitSizePx * 0.92f) : std::round(32.0f * scale);
    float const actionGap   = std::round(isSideSheet ? (7.0f * dp) : (8.0f * scale));
    float const actionZoneH = actPadY * 2.0f + primaryH + actionGap + secondaryH;
    float const scrollH     = std::max(0.0f, panelH - actionZoneH);

    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
    ImGuiWindowFlags scrollFlags = isSideSheet ? ImGuiWindowFlags_NoScrollbar : ImGuiWindowFlags_None;
    ImGui::BeginChild("##rb-detail-scroll", {panelW, scrollH}, false, scrollFlags);
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(kFontScaleBody);

    float y = padY;

    // Hero 16:9 preview with clean 8dp radius, delicate rim, quiet duration pill, and hover-only play ring.
    float const maxPrevH = isSideSheet ? std::clamp(panelH * 0.28f, 68.0f * dp, 124.0f * dp)
                                       : std::max(84.0f * scale, panelH * 0.28f);
    float const prevW    = std::min(innerW, maxPrevH * (16.0f / 9.0f));
    float const prevH    = std::round(prevW * 9.0f / 16.0f);
    float const prevX    = padX + std::floor((innerW - prevW) * 0.5f);
    float const prevR    = std::round(8.0f * scale);

    ImGui::SetCursorPos({prevX, y});
    ImVec2 const prevMin = ImGui::GetCursorScreenPos();
    ImVec2 const prevMax{prevMin.x + prevW, prevMin.y + prevH};
    drawPreview(replay, {prevW, prevH}, prevR, ImDrawFlags_RoundCornersAll, dp);

    ImDrawList* const scrollDraw = ImGui::GetWindowDrawList();
    scrollDraw->AddRect(prevMin, prevMax, theme::kBorderSubtle, prevR, 0, 1.0f);

    // Clickable preview opens playable replay; play ring reveals gently on pointer hover only.
    ImGui::SetCursorPos({prevX, y});
    bool const prevClicked = ImGui::InvisibleButton("##rb-detail-preview-hit", {prevW, prevH});
    bool const prevHovered = ImGui::IsItemHovered();
    if (prevClicked && replay.canOpen) openSelected();

    float const detailPlayVis =
        (replay.canOpen && !tokens.isTouch())
            ? mAnimator.animate("detail-play", replay.replayId, prevHovered ? 1.0f : 0.0f, true)
            : 0.0f;
    if (detailPlayVis > 0.01f) {
        float const playR = std::clamp(prevH * 0.17f, 16.0f * scale, 22.0f * scale);
        drawPlayCircleOverlay(
            scrollDraw,
            {(prevMin.x + prevMax.x) * 0.5f, (prevMin.y + prevMax.y) * 0.5f},
            playR,
            detailPlayVis,
            prevHovered
        );
    }

    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const       durPadX = std::round(6.0f * scale);
    float const       durPadY = std::round(2.0f * scale);
    float const       durR    = std::round(5.0f * scale);
    std::string const durStr  = formatDurationCompact(replay);
    ImVec2 const      durSz   = measureCornerPill(durStr, durPadX, durPadY);
    float const       durIns  = std::round(7.0f * scale);
    drawCornerPill(
        scrollDraw,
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

    y += prevH + std::round(isSideSheet ? (9.0f * dp) : (12.0f * scale));

    ImVec2 const scrollWinPos = ImGui::GetWindowPos();
    ImVec2 const contentOrigin{scrollWinPos.x - ImGui::GetScrollX(), scrollWinPos.y - ImGui::GetScrollY()};
    auto const   status = replayStatusInfo(replay);

    // Title (Docked/Overlay) + calm inline status strip (dot + status + muted version/compat note).
    if (!isSideSheet) {
        ImGui::SetWindowFontScale(kFontScaleDetailTitle);
        float const titleH = ImGui::GetFontSize();
        drawEllipsizedText(
            replay.displayName(),
            {contentOrigin.x + padX, contentOrigin.y + y},
            contentOrigin.x + padX + innerW,
            theme::kText
        );
        y += titleH + std::round(6.0f * scale);
    }

    ImGui::SetWindowFontScale(kFontScaleMeta);
    float const statusLineH = ImGui::GetFontSize();
    float const dotDiam     = std::max(6.0f, std::round(6.0f * (isSideSheet ? dp : scale)));
    float const dotR        = dotDiam * 0.5f;
    float const statusX     = contentOrigin.x + padX;
    float const statusRight = statusX + innerW;
    float const statusY     = contentOrigin.y + y;

    scrollDraw->AddCircleFilled({statusX + dotR, statusY + statusLineH * 0.5f}, dotR, status.dotColor, 16);
    float const stateTextX = statusX + dotDiam + std::round(6.0f * scale);
    float const stateW     = textWidth(status.stateLabel);
    drawEllipsizedText(
        status.stateLabel,
        {stateTextX, statusY + textOpticalOffsetY()},
        statusRight,
        theme::kTextSecondary
    );

    std::string inlineNote;
    if (!status.versionTag.empty()) {
        inlineNote = " · " + status.versionTag;
    }
    if (!status.compatNote.empty()) {
        inlineNote += " · " + status.compatNote;
    }
    float const noteX = stateTextX + stateW;
    if (!inlineNote.empty() && noteX + 12.0f < statusRight) {
        drawEllipsizedText(inlineNote, {noteX, statusY + textOpticalOffsetY()}, statusRight, theme::kTextDim);
    }
    ImGui::SetWindowFontScale(kFontScaleBody);
    y += statusLineH + std::round(isSideSheet ? (8.0f * dp) : (12.0f * scale));

    // Unified flat Key-Value definition rows (zero boxed cards).
    std::string const worldVal =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const durationVal = formatDurationCompact(replay);
    std::string const sizeVal     = formatSize(replay.fileSize);
    std::string const modifiedVal = formatModifiedTime(replay.lastModified, false);
    std::string const versionVal =
        replay.gameVersion.empty() ? "playback.replayBrowser.unknown"_tr() : replay.gameVersion;
    std::string const compatVal = compatModeLabel(replay.compatibilityMode);

    struct DetailFieldRow {
        std::string label;
        std::string value;
        ImU32       valueColor;
    };
    std::array<DetailFieldRow, 6> const rows{{
        DetailFieldRow{"playback.replayBrowser.field.world"_tr(),        worldVal,    theme::kText                            },
        DetailFieldRow{"playback.replayBrowser.field.duration"_tr(),     durationVal, theme::kText                            },
        DetailFieldRow{"playback.replayBrowser.field.size"_tr(),         sizeVal,     theme::kText                            },
        DetailFieldRow{"playback.replayBrowser.field.modified"_tr(),     modifiedVal, theme::kText                            },
        DetailFieldRow{"playback.replayBrowser.compat.versionLabel"_tr(), versionVal, theme::kText                            },
        DetailFieldRow{"playback.replayBrowser.compat.compatLabel"_tr(), compatVal,   compatModeColor(replay.compatibilityMode)},
    }};

    float const rowH    = isSideSheet ? std::round(30.0f * dp) : std::round(29.0f * scale);
    float const rowGapX = std::round(12.0f * scale);
    float const rowLeft = contentOrigin.x + padX;
    float const rowRight = rowLeft + innerW;

    scrollDraw->AddLine({rowLeft, contentOrigin.y + y}, {rowRight, contentOrigin.y + y}, theme::kBorderSubtle, 1.0f);

    ImGui::SetWindowFontScale(kFontScaleMeta);
    float const kvFontH = ImGui::GetFontSize();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        float const rowTop  = contentOrigin.y + y;
        float const textY   = rowTop + (rowH - kvFontH) * 0.5f + textOpticalOffsetY();
        float const labelW  = std::min(textWidth(rows[i].label), innerW * 0.48f);
        drawEllipsizedText(rows[i].label, {rowLeft, textY}, rowLeft + labelW + 2.0f, theme::kTextDim);

        float const       valMaxW   = std::max(24.0f, innerW - labelW - rowGapX);
        std::string const fittedVal = ellipsizeText(rows[i].value, valMaxW);
        float const       valW      = textWidth(fittedVal);
        float const       valX      = std::max(rowLeft + labelW + rowGapX, rowRight - valW);
        drawEllipsizedText(fittedVal, {valX, textY}, rowRight, rows[i].valueColor);

        y += rowH;
        if (i + 1 < rows.size()) {
            scrollDraw->AddLine({rowLeft, contentOrigin.y + y}, {rowRight, contentOrigin.y + y}, theme::kBorderSubtle, 1.0f);
        }
    }
    ImGui::SetWindowFontScale(kFontScaleBody);
    y += std::round(isSideSheet ? (8.0f * dp) : (10.0f * scale));

    // Problem callout for broken/incompatible replays.
    if (!replay.canOpen && !replay.problem.empty()) {
        std::string const probText = "playback.replayBrowser.problemValue"_tr(replay.problem);
        ImGui::SetCursorPos({padX, y});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kButtonDanger);
        ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonDangerBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(10.0f * scale), std::round(8.0f * scale)});
        ImGui::BeginChild(
            "##rb-problem-box",
            {innerW, 0.0f},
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
        y += boxH + std::round(8.0f * scale);
    }

    // Ensure scroll region knows full content height.
    ImGui::SetCursorPos({padX, y});
    ImGui::Dummy({1.0f, padY});
    ImGui::EndChild();

    // Pinned bottom action stack separated by a delicate top hairline.
    ImVec2 const bodyPos = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(
        {bodyPos.x, bodyPos.y + scrollH},
        {bodyPos.x + panelW, bodyPos.y + scrollH},
        theme::kBorderSubtle,
        1.0f
    );

    float const actY = scrollH + actPadY;
    ImGui::SetCursorPos({padX, actY});
    ImGui::BeginDisabled(!replay.canOpen);
    std::string const openLabel = "playback.replayBrowser.action.openEditor"_tr();
    if (styledButton("##rb-open-editor", ICON_PLAY, openLabel, {innerW, primaryH}, ActionButtonTone::Primary, btnR, iconGap)) {
        openSelected();
    }
    ImGui::EndDisabled();

    float const       secY        = actY + primaryH + actionGap;
    std::string const renameLabel = "playback.replayBrowser.action.rename"_tr();
    std::string const deleteLabel = "playback.replayBrowser.action.delete"_tr();

    if (isSideSheet) {
        float const halfW = std::floor((innerW - actionGap) * 0.5f);
        ImGui::SetCursorPos({padX, secY});
        ImGui::BeginDisabled(!replay.canOpen);
        if (styledButton("##rb-rename", nullptr, renameLabel, {halfW, secondaryH}, ActionButtonTone::Secondary, btnR, iconGap)) {
            openRenameDialog();
        }
        ImGui::EndDisabled();

        ImGui::SetCursorPos({padX + halfW + actionGap, secY});
        if (styledButton("##rb-delete", ICON_DELETE, deleteLabel, {innerW - halfW - actionGap, secondaryH}, ActionButtonTone::Danger, btnR, iconGap)) {
            mShowDeleteDialog = true;
        }
    } else {
        float const thirdW = std::floor((innerW - actionGap * 2.0f) * (1.0f / 3.0f));
        float const lastW  = innerW - thirdW * 2.0f - actionGap * 2.0f;

        ImGui::SetCursorPos({padX, secY});
        ImGui::BeginDisabled(!replay.canOpen);
        if (styledButton("##rb-rename", nullptr, renameLabel, {thirdW, secondaryH}, ActionButtonTone::Secondary, btnR, iconGap)) {
            openRenameDialog();
        }
        ImGui::EndDisabled();

        ImGui::SetCursorPos({padX + thirdW + actionGap, secY});
        if (supportsReveal) {
            std::string const folderLabel = "playback.replayBrowser.action.showInFolder"_tr();
            bool const        showFolderText =
                iconLabelWidth(ICON_FOLDER_OPEN, folderLabel, iconGap) + std::round(12.0f * scale) <= thirdW;
            if (styledButton(
                    "##rb-folder",
                    ICON_FOLDER_OPEN,
                    showFolderText ? std::string_view{folderLabel} : std::string_view{},
                    {thirdW, secondaryH},
                    ActionButtonTone::Secondary,
                    btnR,
                    iconGap
                )) {
                auto action     = makeAction(playback::state::EditorActionType::ShowReplayInFolder);
                action.replayId = replay.replayId;
                submit(std::move(action));
            }
            tooltip(folderLabel.c_str());
        } else {
            std::string const copyLabel = "playback.replayBrowser.action.copyPath"_tr();
            bool const        showCopyText =
                iconLabelWidth(ICON_COPY, copyLabel, iconGap) + std::round(12.0f * scale) <= thirdW;
            if (styledButton(
                    "##rb-copy-path",
                    ICON_COPY,
                    showCopyText ? std::string_view{copyLabel} : std::string_view{},
                    {thirdW, secondaryH},
                    ActionButtonTone::Secondary,
                    btnR,
                    iconGap
                )) {
                ImGui::SetClipboardText(replay.path.string().c_str());
            }
            tooltip(copyLabel.c_str());
        }

        ImGui::SetCursorPos({padX + (thirdW + actionGap) * 2.0f, secY});
        bool const showDeleteIcon =
            iconLabelWidth(ICON_DELETE, deleteLabel, iconGap) + std::round(12.0f * scale) <= lastW;
        if (styledButton(
                "##rb-delete",
                showDeleteIcon ? ICON_DELETE : nullptr,
                deleteLabel,
                {lastW, secondaryH},
                ActionButtonTone::Danger,
                btnR,
                iconGap
            )) {
            mShowDeleteDialog = true;
        }
    }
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
        float const ins        = std::clamp(minDim * 0.10f, 6.0f, 12.0f);
        float const arm        = std::clamp(minDim * 0.11f, 6.0f, 11.0f);
        ImU32 const bracketCol = isBroken ? IM_COL32(0xef, 0x44, 0x44, 0x1c) : IM_COL32(0xff, 0xff, 0xff, 0x0d);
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
    float captionAlpha = 0.0f;
    bool const showCaption = !isBroken && size.y >= 88.0f * safeDp;
    if (!isBroken) {
        auto& load = mPreviewLoads[replay.replayId];
        load.wait += ImGui::GetIO().DeltaTime;
        load.fade  = 0.0f;
        if (showCaption) {
            captionAlpha = std::clamp((load.wait - 0.45f) / 0.25f, 0.0f, 1.0f);
        }
    }

    float const radius = std::clamp(minDim * 0.20f, 12.0f, 24.0f);
    float const capGap = std::round(7.0f * safeDp);
    float const capH   = ImGui::GetFontSize() * kFontScaleBadge;
    float const yShift = (showCaption && captionAlpha > 0.01f) ? -((capGap + capH) * 0.45f * captionAlpha) : 0.0f;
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

void SelectReplayScreen::drawDeleteDialog() {
    namespace ui                   = playback::editor::ui;
    constexpr char const* deleteId = "##delete-replay";
    if (mShowDeleteDialog) ImGui::OpenPopup(deleteId);
    if (ui::beginMessageDialog(
            deleteId,
            ICON_DELETE,
            theme::kError,
            "playback.replayBrowser.dialog.delete.title"_tr(),
            kFontScaleBody
        )) {
        ui::dialogText("playback.replayBrowser.dialog.delete.confirm"_tr());
        ui::dialogText("playback.replayBrowser.dialog.delete.irreversible"_tr(), true);
        std::string const cancel        = "playback.replayBrowser.dialog.cancel"_tr();
        std::string const confirmDelete = "playback.replayBrowser.dialog.delete.confirmButton"_tr();
        int const         choice        = ui::dialogButtons({
            ui::DialogButton{cancel,        ui::DialogButtonKind::Secondary, false},
            ui::DialogButton{confirmDelete, ui::DialogButtonKind::Danger,    false},
        });
        if (choice == 1) {
            auto action = makeAction(playback::state::EditorActionType::DeleteReplays);
            action.replayIds.assign(mSelectedIds.begin(), mSelectedIds.end());
            submit(std::move(action));
            mDetailDrawerOpen = false;
        }
        if (choice >= 0) {
            mShowDeleteDialog = false;
            ImGui::CloseCurrentPopup();
        }
        ui::endMessageDialog();
    }
    if (mState && !mState->error.empty()) {
        constexpr char const* errorId = "##replay-operation-failed";
        ImGui::OpenPopup(errorId);
        if (ui::beginMessageDialog(
                errorId,
                ICON_WARNING,
                theme::kError,
                "playback.replayBrowser.dialog.operationFailed"_tr(),
                kFontScaleBody
            )) {
            ui::dialogText(mState->error, true);
            std::string const ok = "playback.replayBrowser.dialog.ok"_tr();
            if (ui::dialogButtons({
                    ui::DialogButton{ok, ui::DialogButtonKind::Primary, false},
            })
                == 0) {
                submit(makeAction(playback::state::EditorActionType::ClearReplayBrowserError));
                ImGui::CloseCurrentPopup();
            }
            ui::endMessageDialog();
        }
    }
}

void SelectReplayScreen::openRenameDialog() {
    auto replay = selectedReplay();
    if (!replay || !(*replay)->canOpen) return;
    mRenameBuffer     = (*replay)->displayName();
    mRenameDialogOpen = true;
}

void SelectReplayScreen::drawRenameDialog() {
    auto              replay      = selectedReplay();
    std::string const renameTitle = "playback.replayBrowser.dialog.rename.title"_tr() + "###rename-replay";
    if (mRenameDialogOpen) {
        ImGui::OpenPopup(renameTitle.c_str());
        mRenameDialogOpen = false;
    }
    namespace ui = playback::editor::ui;
    if (!ui::beginMessageDialog(
            renameTitle.c_str(),
            ICON_FILE,
            theme::kAccent,
            "playback.replayBrowser.dialog.rename.title"_tr(),
            kFontScaleBody
        ))
        return;

    ui::dialogText("playback.replayBrowser.dialog.rename.description"_tr(), true);

    std::array<char, 256> buffer{};
    std::copy_n(mRenameBuffer.data(), std::min(mRenameBuffer.size(), buffer.size() - 1), buffer.data());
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
    if (edited) mRenameBuffer = buffer.data();

    std::string const cancel = "playback.replayBrowser.dialog.cancel"_tr();
    std::string const save   = "playback.replayBrowser.dialog.rename.save"_tr();
    int const         choice = ui::dialogButtons({
        ui::DialogButton{cancel, ui::DialogButtonKind::Secondary, false                        },
        ui::DialogButton{save,   ui::DialogButtonKind::Primary,   mRenameBuffer.empty() || !replay},
    });
    if (choice == 1) {
        auto action     = makeAction(playback::state::EditorActionType::RenameReplay);
        action.replayId = (*replay)->replayId;
        action.name     = mRenameBuffer;
        submit(std::move(action));
    }
    if (choice >= 0) ImGui::CloseCurrentPopup();

    ui::endMessageDialog();
}

} // namespace playback::screen::select_replay
