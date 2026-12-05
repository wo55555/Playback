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
constexpr float kFontScaleBadge       = 0.88f;
constexpr float kFontScaleMeta        = 0.90f;
constexpr float kFontScaleBody        = 1.00f;
constexpr float kFontScaleCardTitle   = 1.10f;
constexpr float kFontScaleDetailTitle = 1.15f;
constexpr float kFontScaleNavTitle    = 1.20f;
constexpr float kFontScaleEmptyIcon   = 1.75f;

// Refined dark surface tones harmonized with EditorTheme semantic accents.
constexpr ImU32 kSurfacePage        = IM_COL32(0x11, 0x13, 0x17, 0xff);
constexpr ImU32 kSurfacePanel       = IM_COL32(0x18, 0x1a, 0x1f, 0xff);
constexpr ImU32 kSurfaceCard        = IM_COL32(0x1f, 0x22, 0x29, 0xff);
constexpr ImU32 kSurfaceCard2       = IM_COL32(0x25, 0x29, 0x32, 0xff);
constexpr ImU32 kSurfaceBorder      = IM_COL32(0x2d, 0x31, 0x3b, 0xff);
constexpr ImU32 kSurfaceBorderHover = IM_COL32(0x46, 0x4c, 0x5c, 0xff);
constexpr ImU32 kSurfaceInput       = IM_COL32(0x14, 0x16, 0x1b, 0xff);
constexpr ImU32 kSurfacePreview     = IM_COL32(0x16, 0x1a, 0x22, 0xff);
constexpr ImU32 kSurfaceScrim       = IM_COL32(0x06, 0x08, 0x0c, 0xaa);
constexpr ImU32 kSurfaceSideSheet   = IM_COL32(0x18, 0x1a, 0x1f, 0xf0);
constexpr ImU32 kPillDarkBg         = IM_COL32(0x0d, 0x10, 0x15, 0xcc);
constexpr ImU32 kColorTextBright    = IM_COL32(0xec, 0xef, 0xf6, 0xff);
constexpr ImU32 kColorSuccess       = IM_COL32(0x4c, 0xc3, 0x8a, 0xff);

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

[[nodiscard]] std::string formatModifiedTime(std::filesystem::file_time_type const& time) {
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
    std::strftime(buf.data(), buf.size(), "%Y-%m-%d %H:%M", &tm);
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
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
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

struct StatusPillStyle {
    std::string text;
    ImU32       bg;
    ImU32       border;
    ImU32       fg;
};

[[nodiscard]] StatusPillStyle thumbnailStatusPill(playback::state::ReplayBrowserEntry const& replay) {
    using playback::core::format::ReplayCompatibilityMode;
    if (!replay.canOpen) {
        return {
            "playback.replayBrowser.compat.brokenBadge"_tr(),
            IM_COL32(0x3a, 0x16, 0x18, 0xe0),
            theme::withAlpha(theme::kError, 0xc8),
            theme::kButtonDangerText,
        };
    }
    if (replay.compatibilityMode == ReplayCompatibilityMode::Upgrade
        || replay.compatibilityMode == ReplayCompatibilityMode::Downgrade) {
        return {
            compatBadgeText(replay.compatibilityMode),
            IM_COL32(0x38, 0x26, 0x12, 0xe0),
            theme::withAlpha(theme::kWarning, 0xc8),
            theme::kButtonWarningText,
        };
    }
    std::string label =
        replay.gameVersion.empty() ? "playback.replayBrowser.compat.playableBadge"_tr() : replay.gameVersion;
    return {
        std::move(label),
        IM_COL32(0x10, 0x2a, 0x20, 0xd8),
        theme::withAlpha(kColorSuccess, 0xa8),
        kColorSuccess,
    };
}

[[nodiscard]] StatusPillStyle detailStatusPill(playback::state::ReplayBrowserEntry const& replay) {
    using playback::core::format::ReplayCompatibilityMode;
    if (!replay.canOpen) {
        return {
            "playback.replayBrowser.compat.brokenBadge"_tr(),
            IM_COL32(0x3a, 0x18, 0x1b, 0xff),
            theme::withAlpha(theme::kError, 0xb8),
            theme::kButtonDangerText,
        };
    }
    if (replay.compatibilityMode == ReplayCompatibilityMode::Upgrade
        || replay.compatibilityMode == ReplayCompatibilityMode::Downgrade) {
        std::string label = compatBadgeText(replay.compatibilityMode);
        if (!replay.gameVersion.empty()) {
            label += " · ";
            label += replay.gameVersion;
        }
        return {
            std::move(label),
            IM_COL32(0x36, 0x27, 0x14, 0xff),
            theme::withAlpha(theme::kWarning, 0xb8),
            theme::kButtonWarningText,
        };
    }
    std::string label = "playback.replayBrowser.compat.playableBadge"_tr();
    if (!replay.gameVersion.empty()) {
        label += " · ";
        label += replay.gameVersion;
    }
    return {
        std::move(label),
        IM_COL32(0x13, 0x2c, 0x22, 0xff),
        theme::withAlpha(kColorSuccess, 0xa8),
        kColorSuccess,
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
        return theme::kError;
    case ReplayCompatibilityMode::SameProtocol:
    default:
        return kColorSuccess;
    }
}

enum class ActionButtonTone { Subtle, Secondary, Primary, Danger };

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
    ImU32 bg          = kSurfaceCard2;
    ImU32 bgHover     = theme::kButtonHover;
    ImU32 bgActive    = theme::kButtonActive;
    ImU32 borderColor = kSurfaceBorder;
    ImU32 fgColor     = kColorTextBright;

    switch (tone) {
    case ActionButtonTone::Primary:
        bg          = theme::kButtonPrimary;
        bgHover     = theme::kButtonPrimaryHover;
        bgActive    = theme::kButtonPrimaryActive;
        borderColor = theme::kButtonPrimaryBorder;
        fgColor     = IM_COL32(0xff, 0xff, 0xff, 0xff);
        break;
    case ActionButtonTone::Danger:
        bg          = theme::kButtonDanger;
        bgHover     = theme::kButtonDangerHover;
        bgActive    = theme::kButtonDangerActive;
        borderColor = theme::kButtonDangerBorder;
        fgColor     = theme::kButtonDangerText;
        break;
    case ActionButtonTone::Subtle:
        bg          = kSurfaceCard;
        bgHover     = kSurfaceCard2;
        bgActive    = theme::kButtonActive;
        borderColor = kSurfaceBorder;
        fgColor     = theme::kText;
        break;
    case ActionButtonTone::Secondary:
    default:
        bg          = kSurfaceCard2;
        bgHover     = theme::kButtonHover;
        bgActive    = theme::kButtonActive;
        borderColor = kSurfaceBorder;
        fgColor     = kColorTextBright;
        break;
    }

    bool const   clicked = ImGui::InvisibleButton(id, size);
    bool const   hovered = ImGui::IsItemHovered();
    bool const   held    = ImGui::IsItemActive();
    ImVec2 const pMin    = ImGui::GetItemRectMin();
    ImVec2 const pMax    = ImGui::GetItemRectMax();
    ImDrawList*  draw    = ImGui::GetWindowDrawList();

    ImU32 const fill = held ? bgActive : (hovered ? bgHover : bg);
    draw->AddRectFilled(pMin, pMax, fill, rounding);
    draw->AddRect(pMin, pMax, hovered ? theme::withAlpha(borderColor, 0xe8) : borderColor, rounding, 0, 1.0f);

    if (icon && *icon) {
        float const iconW      = iconVisualWidth(icon);
        float const leadGap    = text.empty() ? 0.0f : iconGap;
        float const labelW     = textWidth(text);
        float const trailGap   = trailingIcon ? iconGap : 0.0f;
        float const groupW     = iconLabelWidth(icon, text, iconGap, trailingIcon);
        float const groupX     = pMin.x + (pMax.x - pMin.x - groupW) * 0.5f;
        bool const  sharesRow  = !text.empty() || trailingIcon;
        float const iconX =
            !sharesRow ? centeredIconX(icon, pMin.x, pMax.x) : iconDrawX(icon, groupX);
        float const iconY =
            sharesRow ? sharedIconBaselineY(pMin.y, pMax.y) : centeredIconY(icon, pMin.y, pMax.y);
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconX, iconY}, fgColor, icon);

        if (!text.empty()) {
            ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
            draw->AddText(
                ImGui::GetFont(),
                ImGui::GetFontSize(),
                {groupX + iconW + leadGap, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
                fgColor,
                text.data(),
                text.data() + text.size()
            );
        }
        if (trailingIcon) {
            float const trailX = groupX + iconW + leadGap + labelW + trailGap;
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(trailingIcon, trailX), iconY}, fgColor, trailingIcon);
        }
    } else if (!text.empty()) {
        ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {pMin.x + (pMax.x - pMin.x - ts.x) * 0.5f, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
            fgColor,
            text.data(),
            text.data() + text.size()
        );
    }
    return clicked;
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
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurfacePanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kSurfaceBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(padding.x), std::round(padding.y)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    bool const open = ImGui::BeginPopup(popupId, ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    return open;
}

bool popupIconMenuItem(char const* id, char const* icon, std::string_view text, float itemHeight, float iconGap) {
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kSurfaceCard2);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, theme::kButtonActive);
    bool const clicked = ImGui::Selectable(id, false, ImGuiSelectableFlags_None, {ImGui::GetContentRegionAvail().x, itemHeight});
    ImGui::PopStyleColor(2);

    ImVec2 const pMin = ImGui::GetItemRectMin();
    ImVec2 const pMax = ImGui::GetItemRectMax();
    float const  padX = std::round(ImGui::GetFontSize() * 0.45f);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    float const  iconY = sharedIconBaselineY(pMin.y, pMax.y);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(icon, pMin.x + padX), iconY}, theme::kText, icon);
    ImVec2 const ts = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {pMin.x + padX + iconVisualWidth(icon) + iconGap, pMin.y + (pMax.y - pMin.y - ts.y) * 0.5f + textOpticalOffsetY()},
        kColorTextBright,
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
    ImVec2 const pMin = ImGui::GetCursorScreenPos();
    ImVec2 const pMax{pMin.x + width, pMin.y + height};
    bool const   hovered = ImGui::IsMouseHoveringRect(pMin, pMax);
    ImDrawList*  draw    = ImGui::GetWindowDrawList();

    draw->AddRectFilled(pMin, pMax, hovered ? kSurfaceCard : kSurfaceInput, rounding);
    draw->AddRect(pMin, pMax, hovered ? kSurfaceBorderHover : kSurfaceBorder, rounding, 0, 1.0f);

    float const iconAreaW  = std::round(height * 0.92f);
    float const clearAreaW = value.empty() ? 0.0f : std::round(height * 0.85f);

    ImGui::InvisibleButton("##search-lead", {iconAreaW, height});
    bool const focusFromIcon = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {centeredIconX(ICON_SEARCH, pMin.x, pMin.x + iconAreaW), centeredIconY(ICON_SEARCH, pMin.y, pMax.y)},
        theme::kTextDim,
        ICON_SEARCH
    );

    float const inputW = std::max(12.0f, width - iconAreaW - clearAreaW - 6.0f);
    std::array<char, 256> buffer{};
    std::copy_n(value.data(), std::min(value.size(), buffer.size() - 1), buffer.data());

    ImGui::SetCursorScreenPos({pMin.x + iconAreaW, pMin.y});
    ImGui::SetNextItemWidth(inputW);
    float const padY = std::max(0.0f, (height - ImGui::GetFontSize()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, padY});
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, kColorTextBright);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, theme::kTextDim);
    if (focusFromIcon) ImGui::SetKeyboardFocusHere();
    std::string const hintStr{hint};
    bool              changed = ImGui::InputTextWithHint(id, hintStr.c_str(), buffer.data(), buffer.size());
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar();
    if (changed) {
        value = buffer.data();
    }

    if (!value.empty()) {
        ImVec2 const clearMin{pMax.x - clearAreaW, pMin.y};
        ImGui::SetCursorScreenPos(clearMin);
        if (ImGui::InvisibleButton("##search-clear", {clearAreaW, height})) {
            value.clear();
            changed = true;
        }
        bool const clearHovered = ImGui::IsItemHovered();
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {centeredIconX(ICON_CLOSE, clearMin.x, pMax.x), centeredIconY(ICON_CLOSE, pMin.y, pMax.y)},
            clearHovered ? kColorTextBright : theme::kTextDim,
            ICON_CLOSE
        );
    }
    return changed;
}

void drawPlayCircleOverlay(ImDrawList* draw, ImVec2 center, float radius, float visibility, bool hovered) {
    if (visibility <= 0.01f) return;
    int const bgAlpha     = static_cast<int>(std::lround(visibility * (hovered ? 215.0f : 175.0f)));
    int const borderAlpha = static_cast<int>(std::lround(visibility * (hovered ? 240.0f : 190.0f)));
    int const iconAlpha   = static_cast<int>(std::lround(visibility * 255.0f));
    draw->AddCircleFilled(center, radius, IM_COL32(0x0c, 0x10, 0x18, bgAlpha), 32);
    draw->AddCircle(
        center,
        radius,
        hovered ? theme::withAlpha(theme::kAccent, borderAlpha) : IM_COL32(0xff, 0xff, 0xff, borderAlpha),
        32,
        1.5f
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
    playback::state::EditorAction action{playback::state::EditorActionType::OpenReplay};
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
        submit({playback::state::EditorActionType::CloseReplayBrowser});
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
        playback::state::EditorAction action{playback::state::EditorActionType::ImportReplay};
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

    auto const solution = core::ui::solveListLayout({dm, tokens, mLastLayoutClass, mDetailDrawerOpen});
    mLastLayoutClass    = solution.layoutClass;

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

    // Full-bleed dark backdrop across the entire display while all interactive chrome stays inside safeRect.
    ImGui::GetWindowDrawList()->AddRectFilled({0.0f, 0.0f}, io.DisplaySize, kSurfacePage);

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

    float const padX    = std::round(isCompact ? (8.0f * dp) : (12.0f * scale));
    float const gap     = std::round(isCompact ? (6.0f * dp) : (8.0f * scale));
    float const btnPadX = std::round(isCompact ? (10.0f * dp) : (10.0f * scale));
    float const iconGap = std::round(5.0f * scale);
    float const rounding = std::round(theme::kButtonRounding * scale);

    float const barW = solution.topBarRect.w;
    float const barH = solution.topBarRect.h;
    // Keep touch controls >= 44dp inside topBarRect; keep desktop controls sleek and balanced.
    float const desiredH = isCompact ? std::max(44.0f * dp, tokens.controlHeightPx)
                                     : std::max(std::round(28.0f * scale), tokens.controlHeightPx);
    float const controlH = isCompact ? std::min(desiredH, barH)
                                     : std::min(desiredH, std::max(22.0f, barH - std::round(10.0f * scale)));
    float const iconW    = controlH;
    float const ctrlY    = std::floor((barH - controlH) * 0.5f);

    ImGui::SetCursorPos({solution.topBarRect.x, solution.topBarRect.y});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kSurfacePanel);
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

    ImVec2 const barPos = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(
        {barPos.x, barPos.y + barH - 1.0f},
        {barPos.x + barW, barPos.y + barH - 1.0f},
        kSurfaceBorder,
        1.0f
    );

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

    float const titleScale = isMedium ? kFontScaleCardTitle : kFontScaleNavTitle;
    ImGui::SetWindowFontScale(titleScale);
    ImVec2 const titleSize = ImGui::CalcTextSize(title.c_str());

    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const  pillPadX        = std::round(7.0f * scale);
    float const  pillPadY        = std::round(3.0f * scale);
    ImVec2 const countShortSize  = measureCornerPill(countShort, pillPadX, pillPadY);
    ImVec2 const countFullSize   = measureCornerPill(countVerbose, pillPadX, pillPadY);
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Compute progressive layout so controls never overflow the right edge at any width.
    bool showBackLabel    = !isMedium;
    bool showTitle        = true;
    bool showCountBadge   = true;
    bool useVerboseCount  = !isCompact && !isMedium;
    bool showSortLabel    = !isMedium;
    bool showImportLabel  = !isMedium;
    bool showViewSwitcher = !isCompact;
    bool showViewLabels   = !isCompact && !isMedium;
    bool inlineSearch     = true;

    float const desiredSearchW = std::round((isCompact ? 160.0f : (isMedium ? 170.0f : 230.0f)) * scale);
    float const minSearchW     = std::round((isCompact ? 104.0f : 110.0f) * scale);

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
        if (!showViewLabels) return iconW;
        float const gW = measureButtonWidth(ICON_GRID, gridLabelTx, btnPadX, iconGap, iconW);
        float const lW = measureButtonWidth(ICON_LIST, listLabelTx, btnPadX, iconGap, iconW);
        return std::max(gW, lW);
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
        if (showViewSwitcher) add(measureViewSegW() * 2.0f);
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

    // Draw left group.
    float x = padX;
    float const backW = showBackLabel ? measureButtonWidth(ICON_BACK, backShort, btnPadX, iconGap, iconW) : iconW;
    ImGui::SetCursorPos({x, ctrlY});
    if (styledButton(
            "##rb-back",
            ICON_BACK,
            showBackLabel ? std::string_view{backShort} : std::string_view{},
            {backW, controlH},
            ActionButtonTone::Subtle,
            rounding,
            iconGap
        )) {
        submit({playback::state::EditorActionType::CloseReplayBrowser});
    }
    tooltip("playback.replayBrowser.navigation.back"_tr().c_str());
    x += backW;

    if (showTitle) {
        x += gap;
        ImGui::SetWindowFontScale(titleScale);
        ImGui::GetWindowDrawList()->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {barPos.x + x, barPos.y + (barH - titleSize.y) * 0.5f + textOpticalOffsetY()},
            kColorTextBright,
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
            ImGui::GetWindowDrawList(),
            {barPos.x + x, barPos.y + std::floor((barH - badgeSize.y) * 0.5f)},
            badgeText,
            isCompact ? theme::withAlpha(theme::kAccent, 0x36) : kSurfaceCard2,
            isCompact ? theme::withAlpha(theme::kAccent, 0x80) : kSurfaceBorder,
            isCompact ? IM_COL32(0x9a, 0xc9, 0xff, 0xff) : theme::kTextDim,
            pillPadX,
            pillPadY,
            badgeSize.y * 0.5f
        );
        x += badgeSize.x;
        ImGui::SetWindowFontScale(kFontScaleBody);
    }

    // Draw right group strictly clamped inside [x + gap, barW - padX].
    float const sortW      = measureSortW();
    float const importW    = measureImportW();
    float const viewSegW   = measureViewSegW();
    float const viewW      = showViewSwitcher ? viewSegW * 2.0f : 0.0f;
    float const rightFixed = measureRightFixed();
    float const availRight = std::max(0.0f, barW - padX - (x + gap));
    float const searchW    = inlineSearch
                               ? std::clamp(availRight - rightFixed - gap, 0.0f, desiredSearchW)
                               : iconW;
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
            mSearch.empty() ? ActionButtonTone::Subtle : ActionButtonTone::Primary,
            rounding,
            iconGap
        );
        ImVec2 const sMin = ImGui::GetItemRectMin();
        ImVec2 const sMax = ImGui::GetItemRectMax();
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

    // Sort & Filter button + popup.
    ImGui::SetCursorPos({rx, ctrlY});
    std::string_view const sortBtnLabel =
        showSortLabel ? (isCompact ? std::string_view{filterLabelTx} : std::string_view{sortFilterTx})
                      : std::string_view{};
    char const* const sortTrail = (showSortLabel && !isCompact) ? ICON_CHEVRON_DOWN : nullptr;
    bool const        sortClicked = styledButton(
        "##rb-sort",
        ICON_SORT,
        sortBtnLabel,
        {sortW, controlH},
        mFilter != ReplayFilter::All ? ActionButtonTone::Primary : ActionButtonTone::Subtle,
        rounding,
        iconGap,
        sortTrail
    );
    ImVec2 const sortMin = ImGui::GetItemRectMin();
    ImVec2 const sortMax = ImGui::GetItemRectMax();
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
                ActionButtonTone::Subtle,
                rounding,
                iconGap
            )) {
            importReplay();
        }
        tooltip("playback.replayBrowser.navigation.importTooltip"_tr().c_str());
        rx += importW + gap;
    }

    // Settings gear popup (Refresh, Disable Server Resource Packs, Recording Indicator position).
    ImGui::SetCursorPos({rx, ctrlY});
    bool const settingsClicked =
        styledButton("##rb-settings", ICON_SETTINGS, {}, {iconW, controlH}, ActionButtonTone::Subtle, rounding, iconGap);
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
            submit({playback::state::EditorActionType::RefreshReplayBrowser});
        }
        ImGui::Separator();
        bool disabled = ports::platformHost().config().replay.disableServerResourcePacks;
        if (ImGui::Checkbox(disablePacksLabel.c_str(), &disabled)) {
            ports::platformHost().config().replay.disableServerResourcePacks = disabled;
            playback::state::EditorAction action{playback::state::EditorActionType::SetDisableServerResourcePacks};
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

    // Segmented [Grid | List] switcher on Medium / Expanded / Studio.
    if (showViewSwitcher && viewW > 0.0f) {
        ImVec2 const segPos{barPos.x + rx, barPos.y + ctrlY};
        ImDrawList*  draw = ImGui::GetWindowDrawList();

        auto drawSeg = [&](char const* segId, char const* icon, std::string_view label, float localX, bool active, ImDrawFlags roundFlags) {
            ImGui::SetCursorPos({localX, ctrlY});
            bool const   clicked = ImGui::InvisibleButton(segId, {viewSegW, controlH});
            bool const   hovered = ImGui::IsItemHovered();
            ImVec2 const pMin    = ImGui::GetItemRectMin();
            ImVec2 const pMax    = ImGui::GetItemRectMax();
            ImU32 const  fill    = active ? (hovered ? theme::kButtonPrimaryHover : theme::kAccent)
                                          : (hovered ? kSurfaceCard2 : kSurfaceCard);
            ImU32 const  fg      = active ? IM_COL32(0xff, 0xff, 0xff, 0xff) : (hovered ? kColorTextBright : theme::kTextDim);
            draw->AddRectFilled(pMin, pMax, fill, rounding, roundFlags);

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

        if (drawSeg("##rb-view-grid", ICON_GRID, gridLabelTx, rx, mViewMode == ViewMode::Grid, ImDrawFlags_RoundCornersLeft)) {
            if (mViewMode != ViewMode::Grid) {
                mViewMode       = ViewMode::Grid;
                mViewTransition = 0.0f;
            }
        }
        tooltip("playback.replayBrowser.navigation.switchToOverview"_tr().c_str());

        if (drawSeg("##rb-view-list", ICON_LIST, listLabelTx, rx + viewSegW, mViewMode == ViewMode::Details, ImDrawFlags_RoundCornersRight)) {
            if (mViewMode != ViewMode::Details) {
                mViewMode       = ViewMode::Details;
                mViewTransition = 0.0f;
            }
        }
        tooltip("playback.replayBrowser.navigation.switchToDetails"_tr().c_str());

        draw->AddRect(segPos, {segPos.x + viewW, segPos.y + controlH}, kSurfaceBorder, rounding, ImDrawFlags_RoundCornersAll, 1.0f);
        draw->AddLine({segPos.x + viewSegW, segPos.y}, {segPos.x + viewSegW, segPos.y + controlH}, kSurfaceBorder, 1.0f);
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
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kSurfacePage);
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
            float const       btnW        = measureButtonWidth(ICON_EXPORT, importFirst, std::round(14.0f * scale), std::round(6.0f * scale), std::round(140.0f * scale));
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
                    std::round(theme::kButtonRounding * scale),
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

    // Subtle desktop bottom path & summary footer.
    if (showFooter && footerH > 0.0f) {
        ImGui::SetCursorPos({0.0f, bodyH});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kSurfacePanel);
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
        float const  fPadX = std::round(12.0f * scale);
        ImGui::GetWindowDrawList()->AddLine(fPos, {fPos.x + solution.gridRect.w, fPos.y}, kSurfaceBorder, 1.0f);

        std::uintmax_t totalBytes{};
        auto const&    items = replays();
        for (std::size_t idx : mVisible) totalBytes += items[idx].fileSize;
        std::string const summaryText = formatSize(totalBytes) + " · " + sortLabel(mSort);
        float const       summaryW    = textWidth(summaryText);
        float const       summaryX    = std::max(fPos.x + fPadX, fPos.x + solution.gridRect.w - fPadX - summaryW);
        float const       textY       = fPos.y + (footerH - ImGui::GetFontSize()) * 0.5f;

        bool const        supportsReveal = ports::platformHost().traits().supportsRevealPath;
        std::string const replayPath     = playback::utils::PathUtils::getReplaysDir().generic_string();
        std::string const shownPath      = supportsReveal ? replayPath : friendlyReplaysLocationLabel();

        drawIconEllipsizedText(
            ICON_OPEN,
            shownPath,
            {fPos.x + fPadX, textY},
            summaryX - std::round(16.0f * scale),
            theme::kTextDim,
            theme::kTextDim,
            std::round(6.0f * scale)
        );
        drawEllipsizedText(
            summaryText,
            {summaryX, textY + textOpticalOffsetY()},
            fPos.x + solution.gridRect.w - fPadX,
            theme::kTextDim
        );
        if (!supportsReveal && ImGui::IsWindowHovered() && tokens.enableHoverTooltips) {
            ImGui::SetTooltip("%s", replayPath.c_str());
        }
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
    float const padY    = std::round(solution.fullBleed ? (8.0f * dp) : (12.0f * scale));
    float const gap     = solution.cardGapPx;
    int const   columns = std::max(1, solution.gridColumns);

    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);
    float const cardW  = std::max(120.0f, std::floor((availW - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns)));

    float const baseFont     = ImGui::GetFontSize();
    float const thumbH       = std::round(std::max(1.0f, cardW - 2.0f) * 9.0f / 16.0f);
    float const footPadY     = std::round(solution.fullBleed ? (7.0f * dp) : (8.0f * scale));
    float const lineGap      = std::round(4.0f * scale);
    float const textBlockH   = std::ceil(baseFont * kFontScaleCardTitle) + lineGap + std::ceil(baseFont * kFontScaleMeta);
    float const overflowSize = solution.showExplicitCardOverflow ? std::max(44.0f * dp, tokens.minHitSizePx) : 0.0f;
    float const footerH      = std::max(footPadY * 2.0f + textBlockH, overflowSize > 0.0f ? overflowSize + std::round(8.0f * dp) : 0.0f);
    float const cardH        = 1.0f + thumbH + footerH;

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
    float const scale        = uiScaleFor(tokens);
    float const dp           = dm.effectiveDpi();
    bool const  selected     = mSelectedIds.contains(replay.replayId);
    bool const  touchLike    = tokens.isTouch() || solution.fullBleed;
    float const rounding     = 8.0f;
    float const baseFont     = ImGui::GetFontSize();
    float const thumbW       = std::max(1.0f, width - 2.0f);
    float const thumbH       = std::round(thumbW * 9.0f / 16.0f);
    float const footPadX     = std::round(solution.fullBleed ? (10.0f * dp) : (10.0f * scale));
    float const footPadY     = std::round(solution.fullBleed ? (7.0f * dp) : (8.0f * scale));
    float const lineGap      = std::round(4.0f * scale);
    float const titleH       = std::ceil(baseFont * kFontScaleCardTitle);
    float const metaH        = std::ceil(baseFont * kFontScaleMeta);
    float const overflowSize = solution.showExplicitCardOverflow ? std::max(44.0f * dp, tokens.minHitSizePx) : 0.0f;
    float const footerH      = std::max(footPadY * 2.0f + titleH + lineGap + metaH, overflowSize > 0.0f ? overflowSize + std::round(8.0f * dp) : 0.0f);
    float const height       = 1.0f + thumbH + footerH;

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmt = mAnimator.animate("card-sel", replay.replayId, selected ? 1.0f : 0.0f, true);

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
    ImU32 const cardFill   = playback::editor::ui::lerpColor(kSurfaceCard, kSurfaceCard2, hoverAmt * 0.85f);
    draw->AddRectFilled(cardMin, cardMax, cardFill, rounding);

    // 16:9 cropped thumbnail inside top of card.
    ImGui::SetCursorPos({1.0f, 1.0f});
    ImVec2 const thumbMin = ImGui::GetCursorScreenPos();
    ImVec2 const thumbMax{thumbMin.x + thumbW, thumbMin.y + thumbH};
    drawPreview(replay, {thumbW, thumbH}, rounding - 1.0f, ImDrawFlags_RoundCornersTop);

    // Subtle bottom gradient scrim over thumbnail bottom edge so corner pills stay legible.
    float const gradH = std::min(thumbH * 0.42f, std::round(36.0f * scale));
    draw->AddRectFilledMultiColor(
        {thumbMin.x, thumbMax.y - gradH},
        thumbMax,
        IM_COL32(0, 0, 0, 0),
        IM_COL32(0, 0, 0, 0),
        IM_COL32(0, 0, 0, 0x90),
        IM_COL32(0, 0, 0, 0x90)
    );

    // Frosted corner pills inside the thumbnail rect.
    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const inset    = std::round(6.0f * scale);
    float const pillPadX = std::round(6.0f * scale);
    float const pillPadY = std::round(2.5f * scale);
    float const pillR    = std::round(4.0f * scale);

    auto const   statusPill = thumbnailStatusPill(replay);
    ImVec2 const statusSz   = measureCornerPill(statusPill.text, pillPadX, pillPadY);
    drawCornerPill(
        draw,
        {thumbMax.x - inset - statusSz.x, thumbMin.y + inset},
        statusPill.text,
        statusPill.bg,
        statusPill.border,
        statusPill.fg,
        pillPadX,
        pillPadY,
        pillR
    );

    std::string const durationText = formatDurationCompact(replay);
    ImVec2 const      durSz        = measureCornerPill(durationText, pillPadX, pillPadY);
    drawCornerPill(
        draw,
        {thumbMin.x + inset, thumbMax.y - inset - durSz.y},
        durationText,
        kPillDarkBg,
        IM_COL32(0xff, 0xff, 0xff, 0x18),
        kColorTextBright,
        pillPadX,
        pillPadY,
        pillR
    );

    std::string const sizeText = formatSize(replay.fileSize);
    ImVec2 const      sizeSz   = measureCornerPill(sizeText, pillPadX, pillPadY);
    if (thumbMin.x + inset + durSz.x + inset + sizeSz.x + inset <= thumbMax.x) {
        drawCornerPill(
            draw,
            {thumbMax.x - inset - sizeSz.x, thumbMax.y - inset - sizeSz.y},
            sizeText,
            kPillDarkBg,
            IM_COL32(0xff, 0xff, 0xff, 0x18),
            theme::kText,
            pillPadX,
            pillPadY,
            pillR
        );
    }
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Centered circular play affordance on selected or pointer-hovered playable card.
    float const playVis =
        replay.canOpen ? mAnimator.animate("card-play", replay.replayId, (selected || (!touchLike && cardHovered)) ? 1.0f : 0.0f, true)
                       : 0.0f;
    ImVec2 const playCenter{(thumbMin.x + thumbMax.x) * 0.5f, (thumbMin.y + thumbMax.y) * 0.5f};
    float const  playRadius = std::clamp(thumbH * 0.18f, 15.0f * scale, 22.0f * scale);

    // Full-card hit area with overlap allowed so foreground touch buttons take priority cleanly.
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

    // Play circle button when already selected on touch (or direct click on play circle).
    bool playClicked = false;
    bool playHovered = false;
    if (replay.canOpen && playVis > 0.05f) {
        float const playHitSize = touchLike ? std::max(44.0f * dp, playRadius * 2.0f) : playRadius * 2.0f;
        ImGui::SetCursorPos({(thumbW - playHitSize) * 0.5f + 1.0f, (thumbH - playHitSize) * 0.5f + 1.0f});
        if (selected && touchLike) {
            playClicked = !overlayActive && ImGui::InvisibleButton("##card-play-btn", {playHitSize, playHitSize});
            playHovered = !overlayActive && ImGui::IsItemHovered();
        } else {
            playHovered = !overlayActive
                       && ImGui::IsMouseHoveringRect(
                              {playCenter.x - playRadius, playCenter.y - playRadius},
                              {playCenter.x + playRadius, playCenter.y + playRadius}
                          );
        }
        drawPlayCircleOverlay(draw, playCenter, playRadius, playVis, playHovered);
    }

    // Explicit >= 44dp touch overflow [⋮] button in footer when required.
    bool        overflowClicked = false;
    bool        overflowHovered = false;
    float const footerTop       = 1.0f + thumbH;
    float       textRightLimit  = cardMax.x - footPadX;

    if (solution.showExplicitCardOverflow) {
        float const ovLocalX = width - footPadX - overflowSize;
        float const ovLocalY = footerTop + std::floor((footerH - overflowSize) * 0.5f);
        ImGui::SetCursorPos({ovLocalX, ovLocalY});
        overflowClicked = !overlayActive
                       && styledButton(
                              "##card-more",
                              ICON_MORE,
                              {},
                              {overflowSize, overflowSize},
                              ActionButtonTone::Secondary,
                              std::round(6.0f * scale),
                              0.0f
                          );
        overflowHovered = !overlayActive && ImGui::IsItemHovered();
        textRightLimit  = cardMin.x + ovLocalX - std::round(8.0f * dp);
    }

    // Footer text: single-line bold title + single-line dim "World · Modified".
    float const textX   = cardMin.x + footPadX;
    float const contentY = cardMin.y + footerTop + std::floor((footerH - (titleH + lineGap + metaH)) * 0.5f);

    std::string const displayName = replay.displayName();
    ImGui::SetWindowFontScale(kFontScaleCardTitle);
    drawEllipsizedText(displayName, {textX, contentY}, textRightLimit, kColorTextBright);

    std::string const worldName =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const metaLine = worldName + " · " + formatModifiedTime(replay.lastModified);

    ImGui::SetWindowFontScale(kFontScaleMeta);
    float metaRight = textRightLimit;
    if (!solution.showExplicitCardOverflow && selected) {
        ImGui::SetWindowFontScale(kFontScaleBadge);
        std::string const selTag  = "playback.replayBrowser.selectedTag"_tr();
        float const       tPadX   = std::round(6.0f * scale);
        float const       tPadY   = std::round(2.0f * scale);
        ImVec2 const      tagSz   = measureCornerPill(selTag, tPadX, tPadY);
        float const       tagLeft = cardMax.x - footPadX - tagSz.x;
        if (tagLeft > textX + std::round(60.0f * scale)) {
            drawCornerPill(
                draw,
                {tagLeft, contentY + titleH + lineGap + (metaH - tagSz.y) * 0.5f},
                selTag,
                theme::withAlpha(theme::kAccent, 0x38),
                theme::withAlpha(theme::kAccent, 0x90),
                IM_COL32(0x9a, 0xc9, 0xff, 0xff),
                tPadX,
                tPadY,
                std::round(4.0f * scale)
            );
            metaRight = tagLeft - std::round(6.0f * scale);
        }
        ImGui::SetWindowFontScale(kFontScaleMeta);
    }
    drawIconEllipsizedText(
        ICON_WORLD,
        metaLine,
        {textX, contentY + titleH + lineGap},
        metaRight,
        theme::kTextDim,
        theme::kTextDim,
        std::round(5.0f * scale)
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Resolve card click priority without double firing.
    if (overflowClicked) {
        select(replay.replayId, visibleIndex, false, false);
        mDetailDrawerOpen = true;
    } else if (playClicked) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (!overflowHovered && !playHovered && cardDoubleClicked && !touchLike) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (!overflowHovered && !playHovered && cardLeftClicked) {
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

    // Crisp selection ring (#3A8CF0, 2px) or subtle card border (#2D313B, 1px).
    ImU32 const borderCol = playback::editor::ui::lerpColor(
        playback::editor::ui::lerpColor(kSurfaceBorder, kSurfaceBorderHover, hoverAmt),
        theme::kAccent,
        selectedAmt
    );
    float const borderThick = 1.0f + selectedAmt;
    draw->AddRect({cardMin.x + 0.5f, cardMin.y + 0.5f}, {cardMax.x - 0.5f, cardMax.y - 0.5f}, borderCol, rounding, 0, borderThick);

    ImGui::EndChild();
    ImGui::PopID();
}

void SelectReplayScreen::drawList(
    core::ui::ListLayoutSolution const& solution,
    core::ui::DisplayMetrics const&     dm,
    core::ui::UiTokens const&           tokens,
    bool                                overlayActive
) {
    float const scale  = uiScaleFor(tokens);
    float const padX   = std::round(14.0f * scale);
    float const padY   = std::round(12.0f * scale);
    float const rowGap = std::round(8.0f * scale);
    float const rowH   = tokens.isTouch() ? std::max(72.0f * dm.effectiveDpi(), std::round(68.0f * scale))
                                          : std::round(66.0f * scale);
    float const rowW   = std::max(120.0f, ImGui::GetContentRegionAvail().x - padX * 2.0f);

    ImGui::SetCursorPos({padX, padY});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, rowGap});

    auto const&      items = replays();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(mVisible.size()), rowH + rowGap);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            auto const visibleIdx = static_cast<std::size_t>(i);
            ImGui::SetCursorPosX(padX);
            drawListRow(items[mVisible[visibleIdx]], visibleIdx, rowW, rowH, solution, tokens, overlayActive);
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
    core::ui::UiTokens const&                  tokens,
    bool                                       overlayActive
) {
    float const scale    = uiScaleFor(tokens);
    bool const  selected = mSelectedIds.contains(replay.replayId);
    float const rounding = 7.0f;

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
    ImU32 const       fill = playback::editor::ui::lerpColor(
        playback::editor::ui::lerpColor(kSurfaceCard, kSurfaceCard2, hoverAmt),
        theme::kAccent,
        selectedAmt * 0.16f
    );
    draw->AddRectFilled(rMin, rMax, fill, rounding);

    float const padY   = std::round(6.0f * scale);
    float const padX   = std::round(8.0f * scale);
    float const thumbH = std::max(24.0f, rowHeight - padY * 2.0f);
    float const thumbW = std::round(thumbH * 16.0f / 9.0f);

    ImGui::SetCursorPos({padX, padY});
    drawPreview(replay, {thumbW, thumbH}, 4.0f);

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

    if (dblClick) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (lClick) {
        auto const& io = ImGui::GetIO();
        select(replay.replayId, visibleIndex, io.KeyCtrl, io.KeyShift);
        if (solution.layoutClass == core::ui::LayoutClass::Medium && !io.KeyCtrl && !io.KeyShift) {
            mDetailDrawerOpen = true;
        }
    }

    // Right-aligned status badge + duration/size column.
    ImGui::SetWindowFontScale(kFontScaleBadge);
    auto const   pill     = thumbnailStatusPill(replay);
    float const  pillPadX = std::round(6.0f * scale);
    float const  pillPadY = std::round(2.5f * scale);
    ImVec2 const pillSz   = measureCornerPill(pill.text, pillPadX, pillPadY);
    std::string const statsText = formatDurationCompact(replay) + " · " + formatSize(replay.fileSize);
    float const       statsW    = textWidth(statsText);
    float const       rightColW = std::max(pillSz.x, statsW);
    float const       rightEdge = rMax.x - std::round(12.0f * scale);
    float const       textX     = rMin.x + padX + thumbW + std::round(12.0f * scale);
    float const       textRight = std::max(textX, rightEdge - rightColW - std::round(12.0f * scale));

    float const topY = rMin.y + std::round(11.0f * scale);
    drawCornerPill(
        draw,
        {rightEdge - pillSz.x, topY},
        pill.text,
        pill.bg,
        pill.border,
        pill.fg,
        pillPadX,
        pillPadY,
        std::round(4.0f * scale)
    );
    drawEllipsizedText(
        statsText,
        {rightEdge - statsW, rMax.y - std::round(12.0f * scale) - ImGui::GetFontSize()},
        rightEdge,
        theme::kTextDim
    );

    // Title + World · Modified.
    ImGui::SetWindowFontScale(kFontScaleCardTitle);
    drawEllipsizedText(replay.displayName(), {textX, topY}, textRight, kColorTextBright);

    ImGui::SetWindowFontScale(kFontScaleMeta);
    std::string const worldName =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const metaLine = worldName + " · " + formatModifiedTime(replay.lastModified);
    drawIconEllipsizedText(
        ICON_WORLD,
        metaLine,
        {textX, rMax.y - std::round(12.0f * scale) - ImGui::GetFontSize()},
        textRight,
        theme::kTextDim,
        theme::kTextDim,
        std::round(5.0f * scale)
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    // Selection ring and subtle left accent bar.
    ImU32 const borderCol = playback::editor::ui::lerpColor(
        playback::editor::ui::lerpColor(kSurfaceBorder, kSurfaceBorderHover, hoverAmt),
        theme::kAccent,
        selectedAmt
    );
    draw->AddRect({rMin.x + 0.5f, rMin.y + 0.5f}, {rMax.x - 0.5f, rMax.y - 0.5f}, borderCol, rounding, 0, 1.0f + selectedAmt * 0.8f);
    if (selectedAmt > 0.01f) {
        float const barInset = rowHeight * 0.20f;
        draw->AddRectFilled(
            {rMin.x + 1.0f, rMin.y + barInset},
            {rMin.x + 4.0f, rMax.y - barInset},
            theme::withAlpha(theme::kAccent, static_cast<int>(selectedAmt * 255.0f)),
            2.0f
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
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurfacePanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kSurfaceBorder);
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
        playback::state::EditorAction action{playback::state::EditorActionType::ShowReplayInFolder};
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
    }

    float const scale = uiScaleFor(tokens);
    float const dp    = dm.effectiveDpi();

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
        draw->AddRectFilled(pMin, pMax, kSurfaceSideSheet, sheetRounding, ImDrawFlags_RoundCornersLeft);
        draw->AddRect(pMin, pMax, kSurfaceBorder, sheetRounding, ImDrawFlags_RoundCornersLeft, 1.0f);
    } else {
        draw->AddRectFilled(pMin, pMax, kSurfacePanel);
        draw->AddLine(pMin, {pMin.x, pMax.y}, kSurfaceBorder, 1.0f);
    }

    // Header row shared by all 3 presentations.
    float const padX    = std::round(isSideSheet ? (12.0f * dp) : (14.0f * scale));
    float const closeSz = isSideSheet ? std::max(44.0f * dp, tokens.minHitSizePx) : std::round(28.0f * scale);
    float const headerH = isSideSheet ? std::max(closeSz + std::round(8.0f * dp), std::round(48.0f * dp))
                                      : std::round(40.0f * scale);

    auto const singleSel = selectedReplay();
    std::string headerTitle;
    if (isSideSheet && singleSel) {
        headerTitle = (*singleSel)->displayName();
    } else {
        headerTitle = "playback.replayBrowser.detailTitle"_tr();
    }

    float titleLeft = pMin.x + padX;
    if (isSideSheet) {
        float const barH = std::round(18.0f * dp);
        float const barY = pMin.y + (headerH - barH) * 0.5f;
        draw->AddRectFilled({titleLeft, barY}, {titleLeft + std::round(3.0f * dp), barY + barH}, theme::kAccent, 2.0f);
        titleLeft += std::round(10.0f * dp);
    }

    float titleRight = pMax.x - padX;
    if (isOverlay) {
        float const closeLocalX = solution.detailRect.w - padX - closeSz;
        float const closeLocalY = std::floor((headerH - closeSz) * 0.5f);
        ImGui::SetCursorPos({closeLocalX, closeLocalY});
        if (styledButton(
                "##rb-detail-close",
                ICON_CLOSE,
                {},
                {closeSz, closeSz},
                ActionButtonTone::Subtle,
                std::round(6.0f * scale),
                0.0f
            )) {
            mDetailDrawerOpen = false;
        }
        titleRight = pMin.x + closeLocalX - std::round(8.0f * scale);
    }

    ImGui::SetWindowFontScale(isSideSheet ? kFontScaleCardTitle : kFontScaleBody);
    drawEllipsizedText(
        headerTitle,
        {titleLeft, pMin.y + (headerH - ImGui::GetFontSize()) * 0.5f + textOpticalOffsetY()},
        titleRight,
        kColorTextBright
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    draw->AddLine({pMin.x, pMin.y + headerH}, {pMax.x, pMin.y + headerH}, kSurfaceBorder, 1.0f);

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
    float const scale  = uiScaleFor(tokens);
    float const dp     = dm.effectiveDpi();
    float const panelW = ImGui::GetWindowWidth();
    float const panelH = ImGui::GetWindowHeight();
    float const padX   = std::round(isSideSheet ? (12.0f * dp) : (14.0f * scale));
    float const padY   = std::round(isSideSheet ? (10.0f * dp) : (12.0f * scale));
    float const innerW = std::max(1.0f, panelW - padX * 2.0f);
    float const btnR   = std::round(theme::kButtonRounding * scale);
    float const iconGap = std::round(6.0f * scale);

    // Multi-selection summary state.
    if (mSelectedIds.size() > 1) {
        std::uintmax_t selectedBytes{};
        for (auto const& item : replays()) {
            if (mSelectedIds.contains(item.replayId)) selectedBytes += item.fileSize;
        }
        std::string const countText = "playback.replayBrowser.selectedCount"_tr(mSelectedIds.size());
        std::string const sizeText  = formatSize(selectedBytes);

        ImGui::SetCursorPos({padX, padY});
        ImVec2 const cardMin = ImGui::GetCursorScreenPos();
        float const  cardH   = std::round(76.0f * scale);
        ImDrawList*  draw    = ImGui::GetWindowDrawList();
        draw->AddRectFilled(cardMin, {cardMin.x + innerW, cardMin.y + cardH}, kSurfaceCard, 8.0f);
        draw->AddRect(cardMin, {cardMin.x + innerW, cardMin.y + cardH}, kSurfaceBorder, 8.0f, 0, 1.0f);

        ImGui::SetWindowFontScale(kFontScaleCardTitle);
        drawEllipsizedText(
            countText,
            {cardMin.x + padX, cardMin.y + std::round(14.0f * scale)},
            cardMin.x + innerW - padX,
            kColorTextBright
        );
        ImGui::SetWindowFontScale(kFontScaleMeta);
        drawEllipsizedText(
            sizeText,
            {cardMin.x + padX, cardMin.y + std::round(44.0f * scale)},
            cardMin.x + innerW - padX,
            theme::kTextDim
        );
        ImGui::SetWindowFontScale(kFontScaleBody);

        float const delBtnH = isSideSheet ? std::max(48.0f * dp, tokens.minHitSizePx) : std::round(38.0f * scale);
        ImGui::SetCursorPos({padX, padY + cardH + std::round(14.0f * scale)});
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

    // Reserve sticky bottom action zone so primary/secondary actions never clip off screen.
    float const primaryH   = isSideSheet ? std::max(48.0f * dp, tokens.minHitSizePx) : std::round(40.0f * scale);
    float const secondaryH = isSideSheet ? std::max(44.0f * dp, tokens.minHitSizePx) : std::round(32.0f * scale);
    float const actionGap  = std::round(isSideSheet ? (8.0f * dp) : (8.0f * scale));
    float const actionZoneH = padY * 2.0f + primaryH + actionGap + secondaryH;
    float const scrollH     = std::max(0.0f, panelH - actionZoneH);

    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::round(theme::kInspectorScrollbar * scale));
    ImGuiWindowFlags scrollFlags = isSideSheet ? ImGuiWindowFlags_NoScrollbar : ImGuiWindowFlags_None;
    ImGui::BeginChild("##rb-detail-scroll", {panelW, scrollH}, false, scrollFlags);
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(kFontScaleBody);

    float y = padY;

    // 16:9 Preview thumbnail with centered play button and duration badge.
    float const maxPrevH = std::max(72.0f * (isSideSheet ? dp : scale), panelH * (isSideSheet ? 0.34f : 0.30f));
    float const prevW    = std::min(innerW, maxPrevH * (16.0f / 9.0f));
    float const prevH    = std::round(prevW * 9.0f / 16.0f);
    float const prevX    = padX + std::floor((innerW - prevW) * 0.5f);

    ImGui::SetCursorPos({prevX, y});
    ImVec2 const prevMin = ImGui::GetCursorScreenPos();
    ImVec2 const prevMax{prevMin.x + prevW, prevMin.y + prevH};
    drawPreview(replay, {prevW, prevH}, 8.0f);

    ImDrawList* const scrollDraw = ImGui::GetWindowDrawList();
    scrollDraw->AddRect(prevMin, prevMax, kSurfaceBorder, 8.0f, 0, 1.0f);

    // Clickable preview opens playable replay.
    ImGui::SetCursorPos({prevX, y});
    bool const prevClicked = ImGui::InvisibleButton("##rb-detail-preview-hit", {prevW, prevH});
    bool const prevHovered = ImGui::IsItemHovered();
    if (prevClicked && replay.canOpen) openSelected();

    if (replay.canOpen) {
        float const playR = std::clamp(prevH * 0.17f, 16.0f * scale, 22.0f * scale);
        drawPlayCircleOverlay(
            scrollDraw,
            {(prevMin.x + prevMax.x) * 0.5f, (prevMin.y + prevMax.y) * 0.5f},
            playR,
            1.0f,
            prevHovered
        );
    }

    auto const statusPill = detailStatusPill(replay);
    ImGui::SetWindowFontScale(kFontScaleBadge);
    float const pillPadX = std::round(7.0f * scale);
    float const pillPadY = std::round(3.0f * scale);
    float const pillR    = std::round(4.0f * scale);

    if (isSideSheet) {
        // SideSheet overlays the status pill inside top-left of preview to conserve vertical space.
        drawCornerPill(
            scrollDraw,
            {prevMin.x + std::round(6.0f * dp), prevMin.y + std::round(6.0f * dp)},
            statusPill.text,
            statusPill.bg,
            statusPill.border,
            statusPill.fg,
            pillPadX,
            pillPadY,
            pillR
        );
    }

    std::string const durStr = formatDurationCompact(replay);
    ImVec2 const      durSz  = measureCornerPill(durStr, pillPadX, pillPadY);
    drawCornerPill(
        scrollDraw,
        {prevMax.x - std::round(6.0f * scale) - durSz.x, prevMax.y - std::round(6.0f * scale) - durSz.y},
        durStr,
        kPillDarkBg,
        IM_COL32(0xff, 0xff, 0xff, 0x18),
        kColorTextBright,
        pillPadX,
        pillPadY,
        pillR
    );
    ImGui::SetWindowFontScale(kFontScaleBody);

    y += prevH + std::round(isSideSheet ? (10.0f * dp) : (12.0f * scale));

    ImVec2 const scrollWinPos = ImGui::GetWindowPos();
    ImVec2 const contentOrigin{scrollWinPos.x - ImGui::GetScrollX(), scrollWinPos.y - ImGui::GetScrollY()};

    // Title + status badge below preview on DockedPane & OverlayDrawer.
    if (!isSideSheet) {
        ImGui::SetWindowFontScale(kFontScaleDetailTitle);
        float const titleH = ImGui::GetFontSize();
        drawEllipsizedText(
            replay.displayName(),
            {contentOrigin.x + padX, contentOrigin.y + y},
            contentOrigin.x + padX + innerW,
            kColorTextBright
        );
        y += titleH + std::round(6.0f * scale);

        ImGui::SetWindowFontScale(kFontScaleBadge);
        ImVec2 const badgeSz = measureCornerPill(statusPill.text, pillPadX, pillPadY);
        drawCornerPill(
            scrollDraw,
            {contentOrigin.x + padX, contentOrigin.y + y},
            statusPill.text,
            statusPill.bg,
            statusPill.border,
            statusPill.fg,
            pillPadX,
            pillPadY,
            badgeSz.y * 0.5f
        );
        ImGui::SetWindowFontScale(kFontScaleBody);
        y += badgeSz.y + std::round(12.0f * scale);
    }

    // Metadata values.
    std::string const worldVal =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const durationVal = formatDurationCompact(replay);
    std::string const sizeVal     = formatSize(replay.fileSize);
    std::string const modifiedVal = formatModifiedTime(replay.lastModified);
    std::string const versionVal =
        replay.gameVersion.empty() ? "playback.replayBrowser.unknown"_tr() : replay.gameVersion;
    std::string const compatVal = compatModeLabel(replay.compatibilityMode);

    if (isSideSheet) {
        // Compact 2x2 rounded metadata tiles matching mobile landscape Board 03.
        float const tileGap = std::round(6.0f * dp);
        float const tileW   = std::floor((innerW - tileGap) * 0.5f);
        float const tilePad = std::round(8.0f * dp);
        float const labelH  = std::ceil(ImGui::GetFontSize() * kFontScaleBadge);
        float const valH    = std::ceil(ImGui::GetFontSize() * kFontScaleBody);
        float const tileH   = tilePad * 2.0f + labelH + std::round(3.0f * dp) + valH;

        struct TileData {
            std::string label;
            std::string value;
        };
        std::array<TileData, 4> const tiles{
            TileData{"playback.replayBrowser.field.world"_tr(),    worldVal   },
            TileData{"playback.replayBrowser.field.duration"_tr(), durationVal},
            TileData{"playback.replayBrowser.field.size"_tr(),     sizeVal    },
            TileData{"playback.replayBrowser.field.modified"_tr(), modifiedVal},
        };

        for (std::size_t i = 0; i < tiles.size(); ++i) {
            int const    col = static_cast<int>(i % 2);
            int const    row = static_cast<int>(i / 2);
            float const  tx  = contentOrigin.x + padX + static_cast<float>(col) * (tileW + tileGap);
            float const  ty  = contentOrigin.y + y + static_cast<float>(row) * (tileH + tileGap);
            ImVec2 const tMin{tx, ty};
            ImVec2 const tMax{tx + tileW, ty + tileH};
            scrollDraw->AddRectFilled(tMin, tMax, kSurfaceCard, 7.0f);
            scrollDraw->AddRect(tMin, tMax, kSurfaceBorder, 7.0f, 0, 1.0f);

            ImGui::SetWindowFontScale(kFontScaleBadge);
            drawEllipsizedText(tiles[i].label, {tx + tilePad, ty + tilePad}, tMax.x - tilePad, theme::kTextDim);
            ImGui::SetWindowFontScale(kFontScaleBody);
            drawEllipsizedText(
                tiles[i].value,
                {tx + tilePad, ty + tilePad + labelH + std::round(3.0f * dp)},
                tMax.x - tilePad,
                kColorTextBright
            );
        }
        y += tileH * 2.0f + tileGap + std::round(8.0f * dp);
    } else {
        // Desktop 2-column metadata grid card matching Board 02.
        float const cardPadX  = std::round(12.0f * scale);
        float const cardPadY  = std::round(10.0f * scale);
        float const colGap    = std::round(12.0f * scale);
        float const rowGap    = std::round(10.0f * scale);
        float const labelH    = std::ceil(ImGui::GetFontSize() * kFontScaleBadge);
        float const valH      = std::ceil(ImGui::GetFontSize() * kFontScaleBody);
        float const cellH     = labelH + std::round(3.0f * scale) + valH;
        float const colW      = std::max(10.0f, (innerW - cardPadX * 2.0f - colGap) * 0.5f);
        float const gridCardH = cardPadY * 2.0f + cellH * 3.0f + rowGap * 2.0f;

        ImVec2 const gMin{contentOrigin.x + padX, contentOrigin.y + y};
        ImVec2 const gMax{gMin.x + innerW, gMin.y + gridCardH};
        scrollDraw->AddRectFilled(gMin, gMax, kSurfaceCard, 8.0f);
        scrollDraw->AddRect(gMin, gMax, kSurfaceBorder, 8.0f, 0, 1.0f);

        auto drawCell = [&](int row, int col, std::string_view label, std::string_view val, ImU32 valColor) {
            float const cx = gMin.x + cardPadX + static_cast<float>(col) * (colW + colGap);
            float const cy = gMin.y + cardPadY + static_cast<float>(row) * (cellH + rowGap);
            ImGui::SetWindowFontScale(kFontScaleBadge);
            drawEllipsizedText(label, {cx, cy}, cx + colW, theme::kTextDim);
            ImGui::SetWindowFontScale(kFontScaleBody);
            drawEllipsizedText(val, {cx, cy + labelH + std::round(3.0f * scale)}, cx + colW, valColor);
        };

        drawCell(0, 0, "playback.replayBrowser.field.world"_tr(), worldVal, kColorTextBright);
        drawCell(0, 1, "playback.replayBrowser.field.duration"_tr(), durationVal, kColorTextBright);
        drawCell(1, 0, "playback.replayBrowser.field.size"_tr(), sizeVal, kColorTextBright);
        drawCell(1, 1, "playback.replayBrowser.field.modified"_tr(), modifiedVal, kColorTextBright);
        drawCell(2, 0, "playback.replayBrowser.compat.versionLabel"_tr(), versionVal, kColorTextBright);
        drawCell(2, 1, "playback.replayBrowser.compat.compatLabel"_tr(), compatVal, compatModeColor(replay.compatibilityMode));

        y += gridCardH + std::round(10.0f * scale);
    }

    // Problem callout for broken/incompatible replays.
    if (!replay.canOpen && !replay.problem.empty()) {
        std::string const probText = "playback.replayBrowser.problemValue"_tr(replay.problem);
        ImGui::SetCursorPos({padX, y});
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0x30, 0x16, 0x19, 0xff));
        ImGui::PushStyleColor(ImGuiCol_Border, theme::withAlpha(theme::kError, 0x90));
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

    // Sticky bottom action zone.
    ImVec2 const bodyPos = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(
        {bodyPos.x, bodyPos.y + scrollH},
        {bodyPos.x + panelW, bodyPos.y + scrollH},
        kSurfaceBorder,
        1.0f
    );

    float const actY = scrollH + padY;
    ImGui::SetCursorPos({padX, actY});
    ImGui::BeginDisabled(!replay.canOpen);
    std::string const openLabel = "playback.replayBrowser.action.openEditor"_tr();
    if (styledButton("##rb-open-editor", ICON_PLAY, openLabel, {innerW, primaryH}, ActionButtonTone::Primary, btnR, iconGap)) {
        openSelected();
    }
    ImGui::EndDisabled();

    float const secY = actY + primaryH + actionGap;
    std::string const renameLabel = "playback.replayBrowser.action.rename"_tr();
    std::string const deleteLabel = "playback.replayBrowser.action.delete"_tr();

    if (isSideSheet) {
        // Phone SideSheet: thumb-friendly 2-button secondary row [Rename] [Delete].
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
        // Desktop DockedPane / OverlayDrawer: [Rename] [Show in Folder / Copy Path] [Delete].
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
            // Drop text if the button is too narrow to hold icon + label comfortably.
            bool const showFolderText =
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
                playback::state::EditorAction action{playback::state::EditorActionType::ShowReplayInFolder};
                action.replayId = replay.replayId;
                submit(std::move(action));
            }
            tooltip(folderLabel.c_str());
        } else {
            std::string const copyLabel = "playback.replayBrowser.action.copyPath"_tr();
            bool const showCopyText =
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
    ImDrawFlags                                roundFlags
) {
    auto start = ImGui::GetCursorScreenPos();
    auto end   = ImVec2(start.x + size.x, start.y + size.y);
    if (!ImGui::IsRectVisible(start, end)) {
        ImGui::Dummy(size);
        return;
    }
    auto* const drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(start, end, kSurfacePreview, rounding, roundFlags);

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
    } else if (!replay.canOpen) {
        // Broken replays without a thumbnail show a clean centered warning emblem.
        ImVec2 const center{(start.x + end.x) * 0.5f, (start.y + end.y) * 0.5f};
        float const  radius = std::clamp(size.y * 0.16f, 14.0f, 22.0f);
        drawList->AddCircleFilled(center, radius, IM_COL32(0x3a, 0x16, 0x18, 0xd8), 28);
        drawList->AddCircle(center, radius, theme::withAlpha(theme::kError, 0xc8), 28, 1.5f);
        drawList->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                centeredIconX(ICON_WARNING, center.x - radius, center.x + radius),
                centeredIconY(ICON_WARNING, center.y - radius, center.y + radius),
            },
            theme::kError,
            ICON_WARNING
        );
        ImGui::Dummy(size);
    } else {
        // Show placeholder label only after decoding has clearly stalled or failed.
        auto& load             = mPreviewLoads[replay.replayId];
        load.wait             += ImGui::GetIO().DeltaTime;
        load.fade              = 0.0f;
        float const labelAlpha = std::clamp((load.wait - 0.6f) / 0.2f, 0.0f, 1.0f);
        if (labelAlpha > 0.0f) {
            auto              center = ImVec2(start.x + size.x * 0.5f, start.y + size.y * 0.5f);
            std::string const msg    = "playback.replayBrowser.previewUnavailable"_tr();
            auto              ts     = ImGui::CalcTextSize(msg.c_str());
            drawList->AddText(
                ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                theme::withAlpha(theme::kTextDim, static_cast<int>(labelAlpha * 255.0f)),
                msg.c_str()
            );
        }
        ImGui::Dummy(size);
    }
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
            {cancel},
            {confirmDelete, ui::DialogButtonKind::Danger}
        });
        if (choice == 1) {
            playback::state::EditorAction action{playback::state::EditorActionType::DeleteReplays};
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
                    {ok, ui::DialogButtonKind::Primary}
            })
                == 0) {
                submit({playback::state::EditorActionType::ClearReplayBrowserError});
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
    ImGui::PushStyleColor(ImGuiCol_Text, kColorTextBright);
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
        {cancel},
        {save, ui::DialogButtonKind::Primary, mRenameBuffer.empty() || !replay}
    });
    if (choice == 1) {
        playback::state::EditorAction action{playback::state::EditorActionType::RenameReplay};
        action.replayId = (*replay)->replayId;
        action.name     = mRenameBuffer;
        submit(std::move(action));
    }
    if (choice >= 0) ImGui::CloseCurrentPopup();

    ui::endMessageDialog();
}

} // namespace playback::screen::select_replay
