#include "SelectReplayScreen.h"

#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/ports/PlatformHost.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/utils/PathUtils.h"
#include "playback/utils/ShellUtils.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>

namespace playback::screen::select_replay {

using namespace playback::i18n::literals;

namespace {

constexpr float kBaseFontSize       = 14.0f;
constexpr float kNavHeight          = 84.0f;
constexpr float kActionBarHeight    = 82.0f;
constexpr float kScreenMargin       = 24.0f;
constexpr float kCardGap            = 16.0f;
constexpr float kControlHeight      = 52.0f;
constexpr float kPanelWidthScale    = 0.86f;
constexpr float kPanelHeightScale   = 0.90f;
constexpr float kPanelMinimumMargin = 24.0f;
constexpr float kTextOpticalOffsetY = -2.0f;

struct NavigationLayoutConfig {
    float titleFontSize       = 28.0f;
    float backIconFontSize    = 24.0f;
    float controlFontSize     = 20.0f;
    float horizontalMargin    = 24.0f;
    float controlGap          = 12.0f;
    float viewGroupGap        = 24.0f;
    float viewSegmentMinWidth = 88.0f;
    float viewRounding        = 4.0f;
    float iconTextGap         = 10.0f;
    float buttonPadding       = 16.0f;
    float popupItemHeight     = 36.0f;
    float searchWidth         = 300.0f;
};

constexpr NavigationLayoutConfig kNavigationLayout{};

struct ContentLayoutConfig {
    float horizontalMargin    = kScreenMargin;
    float bottomMargin        = 16.0f;
    float locationHeight      = 42.0f;
    float locationVerticalGap = 12.0f;
};

constexpr ContentLayoutConfig kContentLayout{};

struct CardLayoutConfig {
    static constexpr int metadataRowCount = 3;

    float previewInset      = 2.0f;
    float horizontalPadding = 14.0f;
    float verticalPadding   = 14.0f;
    float titleFontSize     = 20.0f;
    float metadataFontSize  = 16.0f;
    // These values are actual gaps between adjacent text boxes, not the more ambiguous baseline advances.
    float titleToMetadataGap = 22.0f;
    float metadataRowGap     = 18.0f;

    [[nodiscard]] constexpr float titleToMetadataAdvance() const { return titleFontSize + titleToMetadataGap; }

    [[nodiscard]] constexpr float metadataRowAdvance() const { return metadataFontSize + metadataRowGap; }

    [[nodiscard]] constexpr float bodyHeight() const {
        return verticalPadding * 2.0f + titleFontSize + titleToMetadataGap + metadataFontSize * metadataRowCount
             + metadataRowGap * (metadataRowCount - 1);
    }
};

constexpr CardLayoutConfig kCardLayout{};

struct DetailsLayoutConfig {
    static constexpr int metadataRowCount = 9;

    float panelGap                    = 16.0f;
    float stackedBreakpoint           = 1080.0f;
    float listWidthRatio              = 0.35f;
    float listMinWidth                = 440.0f;
    float listMaxWidth                = 560.0f;
    float stackedListHeightRatio      = 0.38f;
    float stackedListMinHeight        = 280.0f;
    float stackedListMaxHeight        = 420.0f;
    float panelRounding               = 6.0f;
    float panelPadding                = 16.0f;
    float listFooterHeight            = 42.0f;
    float listFooterPaddingX          = 16.0f;
    float listItemHeight              = 120.0f;
    float listItemGap                 = 10.0f;
    float listItemHorizontalPadding   = 8.0f;
    float listTextVerticalPadding     = 12.0f;
    float thumbnailToTextGap          = 14.0f;
    float footerGroupGap              = 12.0f;
    float thumbnailWidthRatio         = 0.34f;
    float thumbnailMinWidth           = 112.0f;
    float thumbnailMaxWidth           = 168.0f;
    float listTitleFontSize           = 20.0f;
    float listMetadataFontSize        = 16.0f;
    float detailPreviewAspectRatio    = 16.0f / 9.0f;
    float detailPreviewMaxHeightRatio = 0.54f;
    float detailPreviewMinHeight      = 180.0f;
    float previewToMetadataGap        = 16.0f;
    float detailContentBottomGap      = 16.0f;
    float detailMetadataFontSize      = 18.0f;
    float metadataLabelWidth          = 150.0f;
    float metadataCellPaddingX        = 16.0f;
    float metadataCellPaddingY        = 10.0f;
    float metadataWrapReserve         = 18.0f;
    float actionButtonGap             = 12.0f;

    [[nodiscard]] constexpr float actionAreaHeight() const { return kControlHeight + panelPadding * 2.0f; }
};

constexpr DetailsLayoutConfig kDetailsLayout{};

constexpr float kFontScaleCardMeta    = kCardLayout.metadataFontSize / kBaseFontSize;
constexpr float kFontScaleCompatBadge = 13.0f / kBaseFontSize;
constexpr float kFontScaleSmall       = 18.0f / kBaseFontSize;
constexpr float kFontScaleCardTitle   = kCardLayout.titleFontSize / kBaseFontSize;
constexpr float kFontScaleListTitle   = kDetailsLayout.listTitleFontSize / kBaseFontSize;
constexpr float kFontScaleListMeta    = kDetailsLayout.listMetadataFontSize / kBaseFontSize;
constexpr float kFontScaleBody        = 24.0f / kBaseFontSize;
constexpr float kFontScaleLarge       = 30.0f / kBaseFontSize;
constexpr float kFontScaleNavTitle    = kNavigationLayout.titleFontSize / kBaseFontSize;
constexpr float kFontScaleNavBackIcon = kNavigationLayout.backIconFontSize / kBaseFontSize;
constexpr float kFontScaleNavControl  = kNavigationLayout.controlFontSize / kBaseFontSize;

constexpr ImU32 kColorAccent        = playback::editor::ui::theme::kAccent;
constexpr ImU32 kColorAccentHover   = IM_COL32(78, 158, 250, 255);
constexpr ImU32 kColorBg            = IM_COL32(22, 23, 25, 255);
constexpr ImU32 kColorPanelBg       = IM_COL32(30, 32, 35, 255);
constexpr ImU32 kColorCardBg        = IM_COL32(25, 27, 29, 255);
constexpr ImU32 kColorCardHoverFill = IM_COL32(38, 41, 45, 255);
constexpr ImU32 kColorCardSelected  = IM_COL32(70, 72, 76, 255);
constexpr ImU32 kColorCardBorder    = IM_COL32(76, 80, 86, 220);
constexpr ImU32 kColorCardHover     = IM_COL32(104, 110, 120, 255);
constexpr ImU32 kColorButton        = IM_COL32(48, 50, 54, 255);
constexpr ImU32 kColorButtonHover   = IM_COL32(64, 67, 72, 255);
constexpr ImU32 kColorButtonActive  = IM_COL32(78, 81, 88, 255);
constexpr ImU32 kColorPreviewBg     = IM_COL32(30, 42, 58, 255);
constexpr ImU32 kColorDanger        = IM_COL32(210, 60, 60, 255);
constexpr ImU32 kColorText            = IM_COL32(238, 240, 244, 255);
constexpr ImU32 kColorTextDim         = IM_COL32(164, 168, 176, 255);
constexpr ImU32 kColorBackdrop        = IM_COL32(0, 0, 0, 88);
constexpr ImU32 kColorOverlayBackdrop = IM_COL32(8, 10, 14, 155);

[[nodiscard]] bool isTouchMode() noexcept {
    return playback::editor::ui::metrics::activeTokens().isTouch();
}

[[nodiscard]] float effectiveControlHeight() noexcept {
    auto const& tokens = playback::editor::ui::metrics::activeTokens();
    if (!tokens.isTouch()) return kControlHeight;
    return std::round(std::max(kControlHeight, std::max(44.0f, tokens.minHitSizePx)));
}

[[nodiscard]] float effectiveNavHeight() noexcept {
    if (!isTouchMode()) return kNavHeight;
    return std::max(kNavHeight, effectiveControlHeight() + 24.0f);
}

[[nodiscard]] float effectiveActionBarHeight() noexcept {
    if (!isTouchMode()) return kActionBarHeight;
    return std::max(kActionBarHeight, effectiveControlHeight() + 24.0f);
}

[[nodiscard]] float effectivePopupItemHeight() noexcept {
    auto const& tokens = playback::editor::ui::metrics::activeTokens();
    if (!tokens.isTouch()) return kNavigationLayout.popupItemHeight;
    return std::round(std::max(kNavigationLayout.popupItemHeight, std::max(44.0f, tokens.minHitSizePx)));
}

[[nodiscard]] float effectiveDetailsActionAreaHeight() noexcept {
    return effectiveControlHeight() + kDetailsLayout.panelPadding * 2.0f;
}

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

// Selection reads as an accent tint over the row, so it stays apparent against the dark panels and is never
// confused with the neutral hover fill.
ImU32 selectionFill(ImU32 idle, ImU32 hover, float hoverAmount, float selectedAmount) {
    using playback::editor::ui::lerpColor;
    ImU32 const neutral  = lerpColor(idle, hover, hoverAmount);
    ImU32 const selected = lerpColor(idle, kColorAccent, 0.30f + 0.06f * hoverAmount);
    return lerpColor(neutral, selected, selectedAmount);
}

float cardPreviewHeight(float width) { return std::max(0.0f, width - kCardLayout.previewInset * 2.0f) * 9.0f / 16.0f; }

float cardHeight(float width) { return kCardLayout.previewInset + cardPreviewHeight(width) + kCardLayout.bodyHeight(); }

std::string formatSize(std::uintmax_t bytes) {
    constexpr std::array<char const*, 4> units{"B", "KB", "MB", "GB"};
    double                               size = static_cast<double>(bytes);
    size_t                               unit = 0;
    while (size >= 1024.0 && unit + 1 < units.size()) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(1) << size << ' ' << units[unit];
    return stream.str();
}

std::string formatDuration(playback::state::ReplayBrowserEntry const& replay) {
    int seconds = (replay.totalTicks > 0 ? replay.totalTicks : replay.durationTicks) / 20;
    return "playback.replayBrowser.duration"_tr(seconds / 60, seconds % 60);
}

std::string formatModifiedTime(std::filesystem::file_time_type const& time) {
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

float textWidth(std::string_view text) {
    if (text.empty()) return 0.0f;
    return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

ImWchar firstCodepoint(char const* text) {
    auto const* bytes = reinterpret_cast<unsigned char const*>(text);
    if ((bytes[0] & 0x80u) == 0) return bytes[0];
    if ((bytes[0] & 0xe0u) == 0xc0u) {
        return static_cast<ImWchar>(((bytes[0] & 0x1fu) << 6) | (bytes[1] & 0x3fu));
    }
    return static_cast<ImWchar>(((bytes[0] & 0x0fu) << 12) | ((bytes[1] & 0x3fu) << 6) | (bytes[2] & 0x3fu));
}

ImFontGlyph const* iconGlyph(char const* icon) {
    auto* baked = ImGui::GetFontBaked();
    return baked ? baked->FindGlyphNoFallback(firstCodepoint(icon)) : nullptr;
}

float iconVisualWidth(char const* icon) {
    if (auto const* glyph = iconGlyph(icon)) return glyph->X1 - glyph->X0;
    return ImGui::CalcTextSize(icon).x;
}

float iconDrawX(char const* icon, float visualLeft) {
    if (auto const* glyph = iconGlyph(icon)) return visualLeft - glyph->X0;
    return visualLeft;
}

float centeredIconY(char const* icon, float minimumY, float maximumY) {
    if (auto const* glyph = iconGlyph(icon)) {
        return minimumY + (maximumY - minimumY - (glyph->Y1 - glyph->Y0)) * 0.5f - glyph->Y0;
    }
    return minimumY + (maximumY - minimumY - ImGui::CalcTextSize(icon).y) * 0.5f;
}

// Per-glyph centering misaligns icons sharing a row, since glyph heights differ.
float sharedIconBaselineY(float minimumY, float maximumY) {
    return minimumY + (maximumY - minimumY - ImGui::GetFontSize()) * 0.5f;
}

float centeredIconX(char const* icon, float minimumX, float maximumX) {
    float const visualLeft = minimumX + (maximumX - minimumX - iconVisualWidth(icon)) * 0.5f;
    return iconDrawX(icon, visualLeft);
}

float iconLabelWidth(char const* icon, std::string_view text, float gap = 6.0f, char const* trailingIcon = nullptr) {
    float const leadingGap    = text.empty() ? 0.0f : gap;
    float const trailingGap   = trailingIcon ? gap : 0.0f;
    float const trailingWidth = trailingIcon ? iconVisualWidth(trailingIcon) : 0.0f;
    return iconVisualWidth(icon) + leadingGap + textWidth(text) + trailingGap + trailingWidth;
}

float toolbarButtonWidth(char const* icon, std::string_view text, char const* trailingIcon = nullptr) {
    return std::ceil(
        iconLabelWidth(icon, text, kNavigationLayout.iconTextGap, trailingIcon) + kNavigationLayout.buttonPadding * 2.0f
    );
}

bool beginAnchoredPopup(char const* popupId, ImVec2 buttonMinimum, ImVec2 buttonMaximum, float minWidth = 200.0f) {
    constexpr float popupGap = 4.0f;
    ImVec2 const    display  = ImGui::GetIO().DisplaySize;
    float const popupWidth = std::min(std::max(buttonMaximum.x - buttonMinimum.x, minWidth), std::max(1.0f, display.x));
    // Kept on screen: a popup wider than the space right of its button shifts left, and one taller than the space
    // below it scrolls.
    float const x         = std::max(0.0f, std::min(buttonMinimum.x, display.x - popupWidth));
    float const y         = buttonMaximum.y + popupGap;
    float const maxHeight = std::max(kNavigationLayout.popupItemHeight * 2.0f, display.y - y - popupGap);

    ImGui::SetNextWindowPos({x, y}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({popupWidth, 0.0f}, {popupWidth, maxHeight});
    // A constrained size is truncated to whole pixels, so fractional padding (it follows the UI scale) would leave
    // the popup a fraction shorter than its content and bring up a scrollbar.
    ImVec2 const padding = ImGui::GetStyle().WindowPadding;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::round(padding.x), std::round(padding.y)});
    bool const open = ImGui::BeginPopup(popupId, ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    return open;
}

void drawClippedText(std::string_view text, ImVec2 position, float clipRight, ImU32 color) {
    if (text.empty() || clipRight <= position.x) return;
    ImVec4 const clip{position.x, position.y, clipRight, position.y + ImGui::GetFontSize() + 2.0f};
    ImGui::GetWindowDrawList()->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        position,
        color,
        text.data(),
        text.data() + text.size(),
        0.0f,
        &clip
    );
}

void drawIconTextLine(
    char const*      icon,
    std::string_view text,
    ImVec2           position,
    float            clipRight,
    ImU32            color,
    float            gap = 6.0f
) {
    ImGui::GetWindowDrawList()
        ->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconDrawX(icon, position.x), position.y}, color, icon);
    drawClippedText(
        text,
        {position.x + iconVisualWidth(icon) + gap, position.y + kTextOpticalOffsetY},
        clipRight,
        color
    );
}

std::string sortLabel(BrowserSort sort) {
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

int compareText(std::string_view left, std::string_view right) {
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

std::string filterLabel(ReplayFilter filter) {
    switch (filter) {
    case ReplayFilter::Playable:
        return "playback.replayBrowser.filter.playable"_tr();
    case ReplayFilter::Broken:
        return "playback.replayBrowser.filter.broken"_tr();
    default:
        return "playback.replayBrowser.filter.all"_tr();
    }
}

void tooltip(char const* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", text);
}

[[nodiscard]] bool hasCompatBadge(playback::state::ReplayBrowserEntry const& replay) {
    using playback::core::format::ReplayCompatibilityMode;
    return replay.canOpen
        && (replay.compatibilityMode == ReplayCompatibilityMode::Upgrade
            || replay.compatibilityMode == ReplayCompatibilityMode::Downgrade);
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

[[nodiscard]] std::string compatBadgeTooltip(playback::state::ReplayBrowserEntry const& replay) {
    std::string const ver = replay.gameVersion.empty() ? "playback.replayBrowser.unknown"_tr() : replay.gameVersion;
    if (replay.compatibilityMode == playback::core::format::ReplayCompatibilityMode::Upgrade) {
        return "playback.replayBrowser.compat.upgradeTooltip"_tr(ver);
    }
    return "playback.replayBrowser.compat.downgradeTooltip"_tr(ver);
}

[[nodiscard]] ImU32 compatModeColor(playback::core::format::ReplayCompatibilityMode mode) {
    using playback::core::format::ReplayCompatibilityMode;
    switch (mode) {
    case ReplayCompatibilityMode::Upgrade:
        return IM_COL32(0x8c, 0xc4, 0xff, 0xff);
    case ReplayCompatibilityMode::Downgrade:
        return playback::editor::ui::theme::kButtonWarningText;
    case ReplayCompatibilityMode::Incompatible:
        return kColorDanger;
    case ReplayCompatibilityMode::SameProtocol:
    default:
        return kColorText;
    }
}

constexpr float kCompatPillHeight   = 22.0f;
constexpr float kCompatPillPaddingX = 8.0f;

[[nodiscard]] float measureCompatPillWidth(std::string_view text) {
    return std::ceil(textWidth(text) + kCompatPillPaddingX * 2.0f);
}

void drawCompatPill(
    char const*                                id,
    playback::state::ReplayBrowserEntry const& replay,
    ImVec2                                     localPos,
    float                                      pillWidth
) {
    bool const  isUpgrade = replay.compatibilityMode == playback::core::format::ReplayCompatibilityMode::Upgrade;
    ImU32 const base      = isUpgrade ? kColorAccent : playback::editor::ui::theme::kWarning;
    ImU32 const textColor = isUpgrade ? IM_COL32(0x8c, 0xc4, 0xff, 0xff)
                                      : playback::editor::ui::theme::kButtonWarningText;
    std::string const label = compatBadgeText(replay.compatibilityMode);

    ImGui::SetCursorPos(localPos);
    ImGui::InvisibleButton(id, {pillWidth, kCompatPillHeight});
    bool const hovered = ImGui::IsItemHovered();

    ImVec2 const      pillMin = ImGui::GetItemRectMin();
    ImVec2 const      pillMax = ImGui::GetItemRectMax();
    ImDrawList* const draw    = ImGui::GetWindowDrawList();
    draw->AddRectFilled(
        pillMin,
        pillMax,
        playback::editor::ui::theme::withAlpha(base, hovered ? 76 : 48),
        kCompatPillHeight * 0.5f
    );
    draw->AddRect(
        pillMin,
        pillMax,
        playback::editor::ui::theme::withAlpha(base, hovered ? 220 : 170),
        kCompatPillHeight * 0.5f,
        0,
        1.0f
    );
    ImVec2 const textSize = ImGui::CalcTextSize(label.c_str());
    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {pillMin.x + (pillWidth - textSize.x) * 0.5f, pillMin.y + (kCompatPillHeight - textSize.y) * 0.5f},
        textColor,
        label.c_str()
    );
    tooltip(compatBadgeTooltip(replay).c_str());
}

void styleButton(bool active = false) {
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, kColorAccent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorAccentHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorAccent);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, kColorButton);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorButtonHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorButtonActive);
    }
}

void popButtonStyle() { ImGui::PopStyleColor(3); }

void drawCenteredIconLabel(
    ImVec2           minimum,
    ImVec2           maximum,
    char const*      icon,
    std::string_view text,
    char const*      trailingIcon = nullptr
) {
    float const iconWidth   = iconVisualWidth(icon);
    float const leadingGap  = text.empty() ? 0.0f : kNavigationLayout.iconTextGap;
    float const labelWidth  = textWidth(text);
    float const trailingGap = trailingIcon ? kNavigationLayout.iconTextGap : 0.0f;
    float const groupWidth  = iconLabelWidth(icon, text, kNavigationLayout.iconTextGap, trailingIcon);
    float const groupX      = minimum.x + (maximum.x - minimum.x - groupWidth) * 0.5f;
    float const iconX =
        text.empty() && !trailingIcon ? centeredIconX(icon, minimum.x, maximum.x) : iconDrawX(icon, groupX);

    ImDrawList* const draw      = ImGui::GetWindowDrawList();
    ImU32 const       color     = ImGui::GetColorU32(kColorText);
    bool const        sharesRow = !text.empty() || trailingIcon;
    float const       iconY =
        sharesRow ? sharedIconBaselineY(minimum.y, maximum.y) : centeredIconY(icon, minimum.y, maximum.y);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), {iconX, iconY}, color, icon);
    if (!text.empty()) {
        ImVec2 const textSize = ImGui::CalcTextSize(text.data(), text.data() + text.size());
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                groupX + iconWidth + leadingGap,
                minimum.y + (maximum.y - minimum.y - textSize.y) * 0.5f + kTextOpticalOffsetY,
            },
            color,
            text.data(),
            text.data() + text.size()
        );
    }
    if (trailingIcon) {
        float const trailingX = groupX + iconWidth + leadingGap + labelWidth + trailingGap;
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {iconDrawX(trailingIcon, trailingX), iconY},
            color,
            trailingIcon
        );
    }
}

bool toolbarButton(
    char const*      id,
    char const*      icon,
    std::string_view text,
    float            width,
    bool             active       = false,
    char const*      trailingIcon = nullptr
) {
    styleButton(active);
    bool const clicked = ImGui::Button(id, {width, effectiveControlHeight()});
    popButtonStyle();

    drawCenteredIconLabel(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), icon, text, trailingIcon);
    return clicked;
}

bool popupIconMenuItem(char const* id, char const* icon, std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, kColorButtonHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, kColorButtonActive);
    bool const clicked = ImGui::Selectable(
        id,
        false,
        ImGuiSelectableFlags_None,
        {ImGui::GetContentRegionAvail().x, effectivePopupItemHeight()}
    );
    ImGui::PopStyleColor(2);

    drawCenteredIconLabel(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), icon, text);
    return clicked;
}

bool viewToggleButton(
    char const*      id,
    std::string_view overviewText,
    std::string_view detailsText,
    float            segmentWidth,
    bool             overviewSelected
) {
    float const  controlHeight = effectiveControlHeight();
    ImVec2 const size{segmentWidth * 2.0f, controlHeight};
    bool const   clicked  = ImGui::InvisibleButton(id, size);
    bool const   hovered  = ImGui::IsItemHovered();
    bool const   held     = ImGui::IsItemActive();
    ImVec2 const minimum  = ImGui::GetItemRectMin();
    ImVec2 const maximum  = ImGui::GetItemRectMax();
    float const  dividerX = minimum.x + segmentWidth;

    auto const backgroundFor = [hovered, held](bool selected) {
        if (selected) return hovered ? kColorButtonHover : kColorCardSelected;
        if (held) return kColorButtonActive;
        if (hovered) return kColorButtonHover;
        return kColorButton;
    };

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(
        minimum,
        {dividerX, maximum.y},
        backgroundFor(overviewSelected),
        kNavigationLayout.viewRounding,
        ImDrawFlags_RoundCornersLeft
    );
    draw->AddRectFilled(
        {dividerX, minimum.y},
        maximum,
        backgroundFor(!overviewSelected),
        kNavigationLayout.viewRounding,
        ImDrawFlags_RoundCornersRight
    );

    auto const drawLabel = [draw, minimum, segmentWidth, controlHeight](std::string_view text, float segmentMinimumX) {
        ImVec2 const textSize = ImGui::CalcTextSize(text.data(), text.data() + text.size());
        draw->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                segmentMinimumX + (segmentWidth - textSize.x) * 0.5f,
                minimum.y + (controlHeight - textSize.y) * 0.5f + kTextOpticalOffsetY,
            },
            kColorText,
            text.data(),
            text.data() + text.size()
        );
    };
    drawLabel(overviewText, minimum.x);
    drawLabel(detailsText, dividerX);

    draw->AddRect(minimum, maximum, kColorCardBorder, kNavigationLayout.viewRounding, ImDrawFlags_RoundCornersAll);
    draw->AddLine({dividerX, minimum.y}, {dividerX, maximum.y}, kColorCardBorder);
    return clicked;
}

bool backButton(char const* id, char const* icon, float size) {
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorButtonHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorButtonActive);
    bool const clicked = ImGui::Button(id, {size, size});
    ImGui::PopStyleColor(3);

    ImVec2 const minimum = ImGui::GetItemRectMin();
    ImVec2 const maximum = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {
            centeredIconX(icon, minimum.x, maximum.x),
            centeredIconY(icon, minimum.y, maximum.y),
        },
        ImGui::GetColorU32(kColorText),
        icon
    );
    return clicked;
}

bool searchInput(
    char const*      id,
    char const*      icon,
    std::string_view hint,
    char*            buffer,
    std::size_t      bufferSize,
    float            width
) {
    float const  controlHeight = effectiveControlHeight();
    ImVec2 const minimum       = ImGui::GetCursorScreenPos();
    ImVec2 const maximum{minimum.x + width, minimum.y + controlHeight};
    bool const   hovered = ImGui::IsMouseHoveringRect(minimum, maximum);
    ImU32 const  bg      = ImGui::GetColorU32(hovered ? kColorButtonHover : kColorButton);
    ImDrawList*  draw    = ImGui::GetWindowDrawList();
    draw->AddRectFilled(minimum, maximum, bg, ImGui::GetStyle().FrameRounding);

    constexpr float iconAreaWidth = 44.0f;
    ImGui::InvisibleButton("##search-leading", {iconAreaWidth, controlHeight});
    bool const focusFromIcon = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    draw->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {
            centeredIconX(icon, minimum.x, minimum.x + iconAreaWidth),
            centeredIconY(icon, minimum.y, maximum.y),
        },
        ImGui::GetColorU32(kColorTextDim),
        icon
    );

    ImGui::SetCursorScreenPos({minimum.x + iconAreaWidth, minimum.y + kTextOpticalOffsetY});
    ImGui::SetNextItemWidth(width - iconAreaWidth - 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, (controlHeight - ImGui::GetFontSize()) * 0.5f});
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, kColorText);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, kColorTextDim);
    if (focusFromIcon) ImGui::SetKeyboardFocusHere();
    std::string const hintText{hint};
    bool const        changed = ImGui::InputTextWithHint(id, hintText.c_str(), buffer, bufferSize);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar();
    return changed;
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
    mSnapshotRevision = revision;
    // Only state for replays that left the library is dropped, so the remaining entries carry on unchanged.
    std::unordered_set<std::string_view> present;
    for (auto const& replay : replays()) present.insert(replay.replayId);
    std::erase_if(mSelectedIds, [&](auto const& id) { return !present.contains(id); });
    std::erase_if(mPreviewLoads, [&](auto const& entry) { return !present.contains(entry.first); });
    mSelectionAnchor.reset();
    mShowDeleteDialog = false;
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

void SelectReplayScreen::draw(playback::state::ReplayBrowserState const& state, SubmitAction const& submitAction) {
    std::optional<std::filesystem::path> pendingImport;
    {
        std::lock_guard lock(mPendingImport->mutex);
        pendingImport = std::move(mPendingImport->path);
        mPendingImport->path.reset();
    }
    if (!state.visible) return;
    mState  = &state;
    mSubmit = &submitAction;
    if (pendingImport) {
        playback::state::EditorAction action{playback::state::EditorActionType::ImportReplay};
        action.path = std::move(*pendingImport);
        submit(std::move(action));
    }
    syncSnapshot();
    mAnimator.beginFrame();
    playback::editor::ui::theme::apply();
    auto const& io = ImGui::GetIO();

    ImVec2 const panelSize{
        std::max(0.0f, std::min(io.DisplaySize.x * kPanelWidthScale, io.DisplaySize.x - kPanelMinimumMargin * 2.0f)),
        std::max(0.0f, std::min(io.DisplaySize.y * kPanelHeightScale, io.DisplaySize.y - kPanelMinimumMargin * 2.0f)),
    };
    ImVec2 const panelMinimum{
        (io.DisplaySize.x - panelSize.x) * 0.5f,
        (io.DisplaySize.y - panelSize.y) * 0.5f,
    };
    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::Begin(
        "##replay-browser",
        nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize
            | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground
    );
    ImGui::PopStyleVar();
    ImGui::SetWindowFontScale(kFontScaleBody);

    auto const        traits        = ports::platformHost().traits();
    ImDrawList* const draw          = ImGui::GetWindowDrawList();
    ImU32 const       backdropColor = (traits.usesOverlayViewport || isTouchMode()) ? kColorOverlayBackdrop : kColorBackdrop;
    draw->AddRectFilled({0.0f, 0.0f}, io.DisplaySize, backdropColor);

    ImGui::SetCursorPos(panelMinimum);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kColorCardBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::BeginChild("##replay-browser-panel", panelSize, true, ImGuiWindowFlags_NoScrollbar);

    ImGui::SetWindowFontScale(kFontScaleBody);
    // Escape belongs to an open dialog first.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        submit({playback::state::EditorActionType::CloseReplayBrowser});
    }

    // Quick operations such as a delete would otherwise flash the whole list grey for a frame.
    mBusyTime           = state.busy() ? mBusyTime + io.DeltaTime : 0.0f;
    float const busyDim = std::clamp((mBusyTime - 0.3f) / 0.2f, 0.0f, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f - (1.0f - ImGui::GetStyle().DisabledAlpha) * busyDim);
    ImGui::BeginDisabled(state.busy());
    ImGui::PopStyleVar();
    drawNavigation();
    ImGui::Separator();

    float const actionHeight = (mViewMode == ViewMode::Grid && !mSelectedIds.empty()) ? effectiveActionBarHeight() : 0.0f;
    mViewTransition          = playback::editor::ui::advanceAnimation(mViewTransition, 1.0f, io.DeltaTime);
    ImGui::BeginChild("##content", {0.0f, -actionHeight}, false, ImGuiWindowFlags_NoScrollbar);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * mViewTransition);
    if (mViewMode == ViewMode::Grid) drawGrid();
    else drawDetails();
    ImGui::PopStyleVar();
    ImGui::EndChild();

    if (mViewMode == ViewMode::Grid && !mSelectedIds.empty()) drawActionBar();
    ImGui::EndDisabled();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImGui::SetWindowFontScale(kFontScaleBody);
    drawDeleteDialog();
    drawRenameDialog();

    ImGui::End();
    mState  = nullptr;
    mSubmit = nullptr;
}

void SelectReplayScreen::drawNavigation() {
    float const navHeight     = effectiveNavHeight();
    float const controlHeight = effectiveControlHeight();
    bool const  supportsFilePicker = ports::platformHost().traits().supportsFilePicker;
    ImGui::BeginChild("##header", {0.0f, navHeight}, false, ImGuiWindowFlags_NoScrollbar);

    float const width  = ImGui::GetWindowWidth();
    float const margin = kNavigationLayout.horizontalMargin;
    float const gap    = kNavigationLayout.controlGap;
    float const iconW  = controlHeight;

    std::string const importLabelText   = "playback.replayBrowser.navigation.import"_tr();
    std::string const filterLabelText   = "playback.replayBrowser.navigation.filter"_tr();
    std::string const sortLabelText     = "playback.replayBrowser.navigation.sort"_tr();
    std::string const overviewLabelText = "playback.replayBrowser.navigation.overview"_tr();
    std::string const detailsLabelText  = "playback.replayBrowser.navigation.details"_tr();
    std::string const title             = "playback.replayBrowser.title"_tr();

    ImGui::SetWindowFontScale(kFontScaleNavTitle);
    ImVec2 const titleSize  = ImGui::CalcTextSize(title.c_str());
    float const  titleX     = margin + iconW + gap;
    float const  titleRight = titleX + titleSize.x;

    ImGui::SetWindowFontScale(kFontScaleNavControl);
    float const viewSegmentW = std::max(
        kNavigationLayout.viewSegmentMinWidth,
        std::ceil(
            std::max(textWidth(overviewLabelText), textWidth(detailsLabelText)) + kNavigationLayout.buttonPadding * 2.0f
        )
    );
    float const viewW = viewSegmentW * 2.0f;
    // On a narrow panel the search box gives up width first; then import and sort drop their labels, which their
    // tooltips still spell out; narrower still, the title goes and the back arrow alone leads the bar.
    constexpr float searchMinWidth   = 180.0f;
    constexpr float searchFloorWidth = 120.0f;
    float const     gapCount         = supportsFilePicker ? 3.0f : 2.0f;
    float const     fixedW           = iconW + viewW + gap * gapCount + kNavigationLayout.viewGroupGap;
    float           controlsLeft     = titleRight + margin;
    float           importW          = supportsFilePicker ? toolbarButtonWidth(ICON_EXPORT, importLabelText) : 0.0f;
    float           sortW            = toolbarButtonWidth(ICON_SORT, sortLabelText, ICON_CHEVRON_DOWN);
    bool const      compact          = fixedW + importW + sortW + searchMinWidth > width - margin - controlsLeft;
    if (compact) {
        if (supportsFilePicker) importW = iconW;
        sortW = toolbarButtonWidth(ICON_SORT, {}, ICON_CHEVRON_DOWN);
    }
    bool const showTitle = fixedW + importW + sortW + searchFloorWidth <= width - margin - controlsLeft;
    if (!showTitle) controlsLeft = margin + iconW + gap;
    float const searchW = std::clamp(
        width - margin - controlsLeft - fixedW - importW - sortW,
        searchFloorWidth,
        kNavigationLayout.searchWidth
    );
    float const ctrlW  = searchW + importW + sortW + fixedW;
    float const startX = std::max(controlsLeft, width - margin - ctrlW);
    float const y      = (navHeight - controlHeight) * 0.5f;

    ImGui::SetWindowFontScale(kFontScaleNavBackIcon);
    ImGui::SetCursorPos({margin, y});
    if (backButton("##back", ICON_BACK, iconW)) submit({playback::state::EditorActionType::CloseReplayBrowser});
    ImGui::SetWindowFontScale(kFontScaleNavControl);
    tooltip("playback.replayBrowser.navigation.back"_tr().c_str());

    if (showTitle) {
        ImGui::SetWindowFontScale(kFontScaleNavTitle);
        ImGui::SetCursorPos({titleX, (navHeight - titleSize.y) * 0.5f + kTextOpticalOffsetY});
        ImGui::PushStyleColor(ImGuiCol_Text, kColorText);
        ImGui::TextUnformatted(title.c_str());
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(kFontScaleNavControl);
    }

    float x = startX;

    ImGui::SetCursorPos({x, y});
    std::array<char, 256> search{};
    std::copy_n(mSearch.data(), std::min(mSearch.size(), search.size() - 1), search.data());
    std::string const searchHint = "playback.replayBrowser.navigation.search"_tr();
    if (searchInput("##search", ICON_SEARCH, searchHint, search.data(), search.size(), searchW)) {
        mSearch = search.data();
        rebuildVisible();
    }
    x += searchW + gap;

    if (supportsFilePicker) {
        ImGui::SetCursorPos({x, y});
        if (toolbarButton("##import", ICON_EXPORT, compact ? std::string_view{} : importLabelText, importW)) {
            importReplay();
        }
        tooltip("playback.replayBrowser.navigation.importTooltip"_tr().c_str());
        x += importW + gap;
    }

    // Keep filtering and sorting in one fixed-label menu so the toolbar stays compact and stable.
    ImGui::SetCursorPos({x, y});
    bool const sortClicked = toolbarButton(
        "##sort",
        ICON_SORT,
        compact ? std::string_view{} : sortLabelText,
        sortW,
        mFilter != ReplayFilter::All,
        ICON_CHEVRON_DOWN
    );
    ImVec2 const sortButtonMinimum = ImGui::GetItemRectMin();
    ImVec2 const sortButtonMaximum = ImGui::GetItemRectMax();
    if (sortClicked) ImGui::OpenPopup("##sort-menu");
    std::string const sortTooltip = filterLabelText + " / " + sortLabelText;
    tooltip(sortTooltip.c_str());
    if (beginAnchoredPopup("##sort-menu", sortButtonMinimum, sortButtonMaximum)) {
        ImGui::SetWindowFontScale(kFontScaleNavControl);
        ImGui::TextDisabled("%s", filterLabelText.c_str());
        for (auto filter : {ReplayFilter::All, ReplayFilter::Playable, ReplayFilter::Broken}) {
            if (ImGui::MenuItem(filterLabel(filter).c_str(), nullptr, mFilter == filter)) {
                mFilter = filter;
                rebuildVisible();
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("%s", sortLabelText.c_str());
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
    x += sortW + gap;

    // Keep refresh available under Settings instead of consuming another toolbar slot.
    ImGui::SetCursorPos({x, y});
    bool const   settingsClicked       = toolbarButton("##settings-button", ICON_SETTINGS, {}, iconW);
    ImVec2 const settingsButtonMinimum = ImGui::GetItemRectMin();
    ImVec2 const settingsButtonMaximum = ImGui::GetItemRectMax();
    if (settingsClicked) ImGui::OpenPopup("##settings");
    tooltip("playback.replayBrowser.navigation.settings"_tr().c_str());
    std::string const disablePacksLabel     = "playback.replayBrowser.navigation.disableServerResourcePacks"_tr();
    float const       settingsPopupMinWidth = std::max(
        200.0f,
        std::ceil(
            textWidth(disablePacksLabel) + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
            + ImGui::GetStyle().WindowPadding.x * 2.0f + 8.0f
        )
    );
    if (beginAnchoredPopup("##settings", settingsButtonMinimum, settingsButtonMaximum, settingsPopupMinWidth)) {
        ImGui::SetWindowFontScale(kFontScaleNavControl);
        std::string const refreshLabel = "playback.replayBrowser.navigation.refresh"_tr();
        if (popupIconMenuItem("##refresh-replay-list", ICON_REFRESH, refreshLabel)) {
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
    x += iconW + kNavigationLayout.viewGroupGap;

    ImGui::SetCursorPos({x, y});
    if (viewToggleButton(
            "##view-mode",
            overviewLabelText,
            detailsLabelText,
            viewSegmentW,
            mViewMode == ViewMode::Grid
        )) {
        mViewMode       = mViewMode == ViewMode::Grid ? ViewMode::Details : ViewMode::Grid;
        mViewTransition = 0.0f;
    }
    std::string const viewTooltip = mViewMode == ViewMode::Grid
                                      ? "playback.replayBrowser.navigation.switchToDetails"_tr()
                                      : "playback.replayBrowser.navigation.switchToOverview"_tr();
    tooltip(viewTooltip.c_str());

    ImGui::EndChild();
}

void SelectReplayScreen::drawPreview(playback::state::ReplayBrowserEntry const& replay, ImVec2 size, float rounding) {
    auto start = ImGui::GetCursorScreenPos();
    auto end   = ImVec2(start.x + size.x, start.y + size.y);
    if (!ImGui::IsRectVisible(start, end)) {
        ImGui::Dummy(size);
        return;
    }
    auto* const drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(start, end, kColorPreviewBg, rounding);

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
        // Thumbnail sources are 16:9; center-crop to the target aspect ratio without stretching.
        constexpr float sourceAspect = 16.0f / 9.0f;
        float const     targetAspect = size.x / size.y;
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
        drawList->AddImageRounded(texture, start, end, uv0, uv1, IM_COL32(255, 255, 255, alpha), rounding);
        ImGui::Dummy(size);
    } else {
        // Thumbnails still decoding get a plain placeholder; the label only appears once loading has clearly failed.
        auto& load              = mPreviewLoads[replay.replayId];
        load.wait              += ImGui::GetIO().DeltaTime;
        load.fade               = 0.0f;
        float const labelAlpha  = std::clamp((load.wait - 0.6f) / 0.2f, 0.0f, 1.0f);
        if (labelAlpha > 0.0f) {
            auto              center = ImVec2(start.x + size.x * 0.5f, start.y + size.y * 0.5f);
            std::string const msg    = "playback.replayBrowser.previewUnavailable"_tr();
            auto              ts     = ImGui::CalcTextSize(msg.c_str());
            drawList->AddText(
                ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                playback::editor::ui::theme::withAlpha(kColorTextDim, static_cast<int>(labelAlpha * 255.0f)),
                msg.c_str()
            );
        }
        ImGui::Dummy(size);
    }
}

void SelectReplayScreen::drawCard(
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width
) {
    bool const  selected      = mSelectedIds.contains(replay.replayId);
    float const previewWidth  = width - kCardLayout.previewInset * 2.0f;
    float const previewHeight = cardPreviewHeight(width);
    float const height        = cardHeight(width);
    float const previewBottom = kCardLayout.previewInset + previewHeight;
    float const titleY        = previewBottom + kCardLayout.verticalPadding;
    float const worldY        = titleY + kCardLayout.titleToMetadataAdvance();
    float const modifiedY     = worldY + kCardLayout.metadataRowAdvance();
    float const footerY       = modifiedY + kCardLayout.metadataRowAdvance();

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmount = mAnimator.animate("card-selected", replay.replayId, selected ? 1.0f : 0.0f, true);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::BeginChild("##card", {width, height}, false, ImGuiWindowFlags_NoScrollbar);
    ImVec2 const cardMinimum = ImGui::GetWindowPos();
    ImVec2 const cardMaximum{cardMinimum.x + width, cardMinimum.y + height};
    // Hit-tested here so the fill, drawn before the button, follows the same hover as the border.
    bool const cardHovered = ImGui::IsMouseHoveringRect(cardMinimum, cardMaximum)
                          && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    float const hoverAmount = mAnimator.animate("card-hover", replay.replayId, cardHovered ? 1.0f : 0.0f, true);
    ImGui::GetWindowDrawList()->AddRectFilled(
        cardMinimum,
        cardMaximum,
        selectionFill(kColorCardBg, kColorCardHoverFill, hoverAmount, selectedAmount),
        8.0f
    );

    ImGui::SetCursorPos({kCardLayout.previewInset, kCardLayout.previewInset});
    drawPreview(replay, {previewWidth, previewHeight}, 8.0f);

    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##select-card", {width, height});
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)
        && ImGui::IsItemHovered()) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        select(replay.replayId, visibleIndex, ImGui::GetIO().KeyCtrl, ImGui::GetIO().KeyShift);
    }

    // Keep full file details in the info-button tooltip without crowding the card body.
    float const infoSize = 28.0f;
    float const infoX    = width - kCardLayout.horizontalPadding - infoSize;
    float const infoY    = titleY - 4.0f;
    ImGui::SetWindowFontScale(kFontScaleCardMeta);
    ImGui::SetCursorPos({infoX, infoY});
    ImGui::InvisibleButton("##card-info", {infoSize, infoSize});
    bool const infoHovered = ImGui::IsItemHovered();

    // Store fade timing in per-card ImGui state; shared state would be reset by every non-hovered card.
    double const        now         = ImGui::GetTime();
    ImGuiStorage* const fadeStorage = ImGui::GetStateStorage();
    ImGuiID const       fadeKey     = ImGui::GetID("##info-fade");
    if (infoHovered) {
        if (fadeStorage->GetFloat(fadeKey, -1.0f) < 0.0f) fadeStorage->SetFloat(fadeKey, static_cast<float>(now));
    } else {
        fadeStorage->SetFloat(fadeKey, -1.0f);
    }
    float tooltipAlpha = 1.0f;
    if (infoHovered) {
        double const elapsed = now - fadeStorage->GetFloat(fadeKey, -1.0f);
        tooltipAlpha         = elapsed <= 0.5 ? 0.0f : static_cast<float>(std::clamp((elapsed - 0.5) / 0.3, 0.0, 1.0));
    }

    ImVec2 const infoMin = ImGui::GetItemRectMin();
    ImVec2 const infoMax{infoMin.x + infoSize, infoMin.y + infoSize};
    if (infoHovered) {
        ImGui::GetWindowDrawList()->AddRectFilled(infoMin, infoMax, kColorButtonHover, 4.0f);
    }
    ImGui::GetWindowDrawList()->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        {centeredIconX(ICON_INFO, infoMin.x, infoMax.x), centeredIconY(ICON_INFO, infoMin.y, infoMax.y)},
        infoHovered ? kColorText : kColorTextDim,
        ICON_INFO
    );
    if (infoHovered) {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, tooltipAlpha);
        ImGui::BeginTooltip();
        ImGui::SetWindowFontScale(kFontScaleCardMeta);
        auto detailRow = [](char const* label, std::string const& value) {
            ImGui::TextDisabled("%s", label);
            ImGui::SameLine();
            ImGui::TextUnformatted(value.c_str());
        };
        detailRow("playback.replayBrowser.field.name"_tr().c_str(), replay.displayName());
        detailRow(
            "playback.replayBrowser.field.world"_tr().c_str(),
            replay.worldName.empty() ? "playback.replayBrowser.unknown"_tr() : replay.worldName
        );
        detailRow("playback.replayBrowser.field.duration"_tr().c_str(), formatDuration(replay));
        detailRow("playback.replayBrowser.field.size"_tr().c_str(), formatSize(replay.fileSize));
        detailRow("playback.replayBrowser.field.modified"_tr().c_str(), formatModifiedTime(replay.lastModified));
        detailRow("playback.replayBrowser.field.fileName"_tr().c_str(), replay.replayId);
        detailRow(
            "playback.replayBrowser.compat.versionLabel"_tr().c_str(),
            replay.gameVersion.empty() ? "playback.replayBrowser.unknown"_tr() : replay.gameVersion
        );
        detailRow(
            "playback.replayBrowser.compat.compatLabel"_tr().c_str(),
            compatModeLabel(replay.compatibilityMode)
        );
        ImGui::Spacing();
        ImGui::TextWrapped("%s", "playback.replayBrowser.pathValue"_tr(replay.path.string()).c_str());
        if (!replay.canOpen) {
            ImGui::Spacing();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(kColorDanger),
                "%s",
                "playback.replayBrowser.problemValue"_tr(replay.problem).c_str()
            );
        }
        ImGui::EndTooltip();
        ImGui::PopStyleVar();
    }

    std::string const displayName = replay.displayName();
    std::string const worldName =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const modified     = formatModifiedTime(replay.lastModified);
    std::string const duration     = formatDuration(replay);
    std::string const size         = formatSize(replay.fileSize);
    float const       contentX     = cardMinimum.x + kCardLayout.horizontalPadding;
    float const       contentRight = cardMaximum.x - kCardLayout.horizontalPadding;
    float const       warningSize  = replay.canOpen ? 0.0f : 26.0f;
    bool const        showCompat   = hasCompatBadge(replay);
    float             pillWidth    = 0.0f;
    float             pillLocalX   = 0.0f;
    if (showCompat) {
        ImGui::SetWindowFontScale(kFontScaleCompatBadge);
        pillWidth  = measureCompatPillWidth(compatBadgeText(replay.compatibilityMode));
        pillLocalX = infoX - pillWidth - 6.0f;
    }
    float const titleRight = showCompat ? (cardMinimum.x + pillLocalX - 8.0f)
                                        : (contentRight - infoSize - warningSize - 8.0f);

    ImGui::SetWindowFontScale(kFontScaleCardTitle);
    drawClippedText(displayName, {contentX, cardMinimum.y + titleY}, titleRight, kColorText);

    ImGui::SetWindowFontScale(kFontScaleCardMeta);
    drawIconTextLine(ICON_WORLD, worldName, {contentX, cardMinimum.y + worldY}, contentRight, kColorTextDim);
    drawIconTextLine(ICON_CALENDAR, modified, {contentX, cardMinimum.y + modifiedY}, contentRight, kColorTextDim);

    float const sizeWidth = iconLabelWidth(ICON_FILE, size);
    float const sizeX     = std::max(contentX, contentRight - sizeWidth);
    drawIconTextLine(
        ICON_CLOCK,
        duration,
        {contentX, cardMinimum.y + footerY},
        std::max(contentX, sizeX - 12.0f),
        kColorTextDim
    );
    drawIconTextLine(ICON_FILE, size, {sizeX, cardMinimum.y + footerY}, contentRight, kColorTextDim);

    if (showCompat) {
        ImGui::SetWindowFontScale(kFontScaleCompatBadge);
        float const pillLocalY = titleY + (kCardLayout.titleFontSize - kCompatPillHeight) * 0.5f - 1.0f;
        drawCompatPill("##card-compat", replay, {pillLocalX, pillLocalY}, pillWidth);
    }

    if (!replay.canOpen) {
        float const warningX = infoX - warningSize - 2.0f;
        ImGui::SetCursorPos({warningX, infoY + 1.0f});
        ImGui::InvisibleButton("##card-warning", {warningSize, warningSize});
        ImVec2 const warningMin = ImGui::GetItemRectMin();
        ImVec2 const warningMax{warningMin.x + warningSize, warningMin.y + warningSize};
        ImGui::GetWindowDrawList()->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {
                centeredIconX(ICON_WARNING, warningMin.x, warningMax.x),
                centeredIconY(ICON_WARNING, warningMin.y, warningMax.y),
            },
            kColorDanger,
            ICON_WARNING
        );
        tooltip(replay.problem.c_str());
    }

    ImGui::GetWindowDrawList()->AddRect(
        {cardMinimum.x + 1.0f, cardMinimum.y + 1.0f},
        {cardMaximum.x - 1.0f, cardMaximum.y - 1.0f},
        playback::editor::ui::lerpColor(
            playback::editor::ui::lerpColor(kColorCardBorder, kColorCardHover, hoverAmount),
            kColorAccent,
            selectedAmount
        ),
        8.0f,
        0,
        1.0f + selectedAmount
    );

    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::PopID();
}

void SelectReplayScreen::drawGrid() {
    auto clearSelectionOnBlankClick = [&] {
        if (mSelectedIds.empty()) return;
        if (!ImGui::IsWindowHovered() || !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsAnyItemHovered()) {
            return;
        }
        mSelectedIds.clear();
        mSelectionAnchor.reset();
    };

    float const availableWidth = ImGui::GetContentRegionAvail().x;
    float const contentOriginX = ImGui::GetCursorPosX();
    float const gridWidth      = std::max(0.0f, availableWidth - kContentLayout.horizontalMargin * 2.0f);
    float const gridX = contentOriginX + std::max(kContentLayout.horizontalMargin, (availableWidth - gridWidth) * 0.5f);
    auto const        traits            = ports::platformHost().traits();
    float const       locationY         = ImGui::GetCursorPosY() + kContentLayout.locationVerticalGap;
    std::string const path              = playback::utils::PathUtils::getReplaysDir().generic_string();
    std::string const displayedLocation = traits.supportsRevealPath ? path : friendlyReplaysLocationLabel();
    std::string const count             = "playback.replayBrowser.visibleCount"_tr(mVisible.size());

    ImGui::SetCursorPos({gridX, locationY});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorPanelBg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 5.0f);
    ImGui::BeginChild(
        "##grid-location",
        {gridWidth, kContentLayout.locationHeight},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    ImGui::SetWindowFontScale(kFontScaleCardMeta);
    ImVec2 const locationMinimum = ImGui::GetWindowPos();
    float const  textY           = locationMinimum.y + (kContentLayout.locationHeight - ImGui::GetFontSize()) * 0.5f;
    ImVec2 const countSize       = ImGui::CalcTextSize(count.c_str());
    float const  countRight      = locationMinimum.x + gridWidth - 12.0f;
    float const  countX          = std::max(locationMinimum.x + 12.0f, countRight - countSize.x);
    drawIconTextLine(ICON_OPEN, displayedLocation, {locationMinimum.x + 12.0f, textY}, countX - 18.0f, kColorTextDim);
    drawClippedText(count, {countX, textY + kTextOpticalOffsetY}, countRight, kColorTextDim);
    if (!traits.supportsRevealPath && ImGui::IsWindowHovered()) {
        ImGui::SetTooltip("%s", path.c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    float const gridStartY = locationY + kContentLayout.locationHeight + kContentLayout.locationVerticalGap;

    if (mVisible.empty()) {
        ImGui::SetWindowFontScale(kFontScaleLarge);
        std::string const empty     = "playback.replayBrowser.empty"_tr();
        ImVec2 const      emptySize = ImGui::CalcTextSize(empty.c_str());
        ImGui::SetCursorPos({gridX + std::max(0.0f, (gridWidth - emptySize.x) * 0.5f), gridStartY + 56.0f});
        ImGui::TextDisabled("%s", empty.c_str());
        ImGui::SetWindowFontScale(kFontScaleBody);
        if (traits.supportsFilePicker) {
            std::string const importFirstLabel = "playback.replayBrowser.importFirst"_tr();
            float const       importWidth      = toolbarButtonWidth(ICON_EXPORT, importFirstLabel);
            ImGui::SetCursorPos({gridX + std::max(0.0f, (gridWidth - importWidth) * 0.5f), gridStartY + 104.0f});
            if (toolbarButton("##import-first", ICON_EXPORT, importFirstLabel, importWidth)) importReplay();
        }
        clearSelectionOnBlankClick();
        return;
    }

    ImGui::SetCursorPos({gridX, gridStartY});
    ImGui::BeginChild("##grid-scroll", {gridWidth, 0.0f}, false, ImGuiWindowFlags_NoScrollbar);

    constexpr float minimumCardWidth = 330.0f;
    int const       capacity = std::max(1, static_cast<int>((gridWidth + kCardGap) / (minimumCardWidth + kCardGap)));
    int const       defaultColumns = std::min(4, capacity);
    int const       columns        = std::min(capacity, std::max(defaultColumns, static_cast<int>(mVisible.size())));
    float const     width          = (gridWidth - (columns - 1) * kCardGap) / columns;
    float const     height         = cardHeight(width);
    int const       rows           = (static_cast<int>(mVisible.size()) + columns - 1) / columns;
    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGuiListClipper clipper;
    clipper.Begin(rows, height + kCardGap);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            for (int column = 0; column < columns; ++column) {
                auto const item = static_cast<std::size_t>(row) * columns + column;
                if (item >= mVisible.size()) break;
                ImGui::SetCursorPos({column * (width + kCardGap), row * (height + kCardGap)});
                drawCard(replays()[mVisible[item]], item, width);
            }
        }
    }

    float const gridHeight = rows * height + std::max(0, rows - 1) * kCardGap;
    ImGui::SetCursorPos({0.0f, gridHeight + kContentLayout.bottomMargin});
    ImGui::Dummy({gridWidth, 1.0f});

    // Only clicks on the true blank canvas reach here; cards, the scrollbar, and header controls are excluded.
    clearSelectionOnBlankClick();
    ImGui::EndChild();
}

void SelectReplayScreen::drawDetailsListItem(
    playback::state::ReplayBrowserEntry const& replay,
    std::size_t                                visibleIndex,
    float                                      width
) {
    bool const  selected       = mSelectedIds.contains(replay.replayId);
    float const itemHeight     = kDetailsLayout.listItemHeight;
    float const thumbnailWidth = std::clamp(
        width * kDetailsLayout.thumbnailWidthRatio,
        kDetailsLayout.thumbnailMinWidth,
        kDetailsLayout.thumbnailMaxWidth
    );
    float const thumbnailHeight = thumbnailWidth * 9.0f / 16.0f;
    float const thumbnailY      = (itemHeight - thumbnailHeight) * 0.5f;

    ImGui::PushID(replay.replayId.c_str());
    float const selectedAmount = mAnimator.animate("details-selected", replay.replayId, selected ? 1.0f : 0.0f, true);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, kDetailsLayout.panelRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::BeginChild("##details-list-item", {width, itemHeight}, false, ImGuiWindowFlags_NoScrollbar);

    ImVec2 const itemMinimum = ImGui::GetWindowPos();
    ImVec2 const itemMaximum{itemMinimum.x + width, itemMinimum.y + itemHeight};
    // Hit-tested here rather than from the overlay button so the fill can be drawn beneath the thumbnail.
    bool const itemHovered = ImGui::IsMouseHoveringRect(itemMinimum, itemMaximum)
                          && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    float const hoverAmount   = mAnimator.animate("details-hover", replay.replayId, itemHovered ? 1.0f : 0.0f, true);
    ImDrawList* const rowDraw = ImGui::GetWindowDrawList();
    rowDraw->AddRectFilled(
        itemMinimum,
        itemMaximum,
        selectionFill(kColorPanelBg, kColorButton, hoverAmount, selectedAmount),
        kDetailsLayout.panelRounding
    );
    if (selectedAmount > 0.0f) {
        rowDraw->AddRect(
            {itemMinimum.x + 0.5f, itemMinimum.y + 0.5f},
            {itemMaximum.x - 0.5f, itemMaximum.y - 0.5f},
            playback::editor::ui::theme::withAlpha(kColorAccent, static_cast<int>(selectedAmount * 255.0f)),
            kDetailsLayout.panelRounding,
            0,
            1.5f
        );
        float const barInset = itemHeight * 0.2f;
        rowDraw->AddRectFilled(
            {itemMinimum.x, itemMinimum.y + barInset},
            {itemMinimum.x + 4.0f, itemMaximum.y - barInset},
            playback::editor::ui::theme::withAlpha(kColorAccent, static_cast<int>(selectedAmount * 255.0f)),
            2.0f
        );
    }
    ImGui::SetCursorPos({kDetailsLayout.listItemHorizontalPadding, thumbnailY});
    ImVec2 const thumbnailMinimum = ImGui::GetCursorScreenPos();
    drawPreview(replay, {thumbnailWidth, thumbnailHeight}, 3.0f);
    ImVec2 const thumbnailMaximum{thumbnailMinimum.x + thumbnailWidth, thumbnailMinimum.y + thumbnailHeight};
    ImGui::GetWindowDrawList()->AddRect(thumbnailMinimum, thumbnailMaximum, kColorCardBorder, 3.0f);

    ImGui::SetCursorPos({0.0f, 0.0f});
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##select-details-item", {width, itemHeight});
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)
        && ImGui::IsItemHovered()) {
        select(replay.replayId, visibleIndex, false, false);
        openSelected();
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        select(replay.replayId, visibleIndex, false, false);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        select(replay.replayId, visibleIndex, false, false);
    }

    // Keep secondary file operations available without crowding the primary action bar.
    if (ImGui::BeginPopupContextItem("##details-item-menu")) {
        ImGui::SetWindowFontScale(kFontScaleNavControl);
        ImGui::BeginDisabled(!replay.canOpen);
        if (ImGui::MenuItem("playback.replayBrowser.action.open"_tr().c_str())) openSelected();
        if (ImGui::MenuItem("playback.replayBrowser.action.edit"_tr().c_str())) openRenameDialog();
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
        if (ImGui::MenuItem("playback.replayBrowser.action.delete"_tr().c_str())) mShowDeleteDialog = true;
        ImGui::EndPopup();
    }

    std::string const displayName = replay.displayName();
    std::string const worldName =
        replay.worldName.empty() ? "playback.replayBrowser.unknownWorld"_tr() : replay.worldName;
    std::string const modified = formatModifiedTime(replay.lastModified);
    std::string const duration = formatDuration(replay);
    float const       textX      = thumbnailMaximum.x + kDetailsLayout.thumbnailToTextGap;
    bool const        showCompat = hasCompatBadge(replay);
    float             pillWidth  = 0.0f;
    if (showCompat) {
        ImGui::SetWindowFontScale(kFontScaleCompatBadge);
        pillWidth = measureCompatPillWidth(compatBadgeText(replay.compatibilityMode));
    }
    float const textRight = itemMaximum.x - kDetailsLayout.listItemHorizontalPadding
                          - (replay.canOpen ? (showCompat ? pillWidth + 8.0f : 0.0f) : 28.0f);

    ImGui::SetWindowFontScale(kFontScaleListTitle);
    float const titleY      = itemMinimum.y + kDetailsLayout.listTextVerticalPadding;
    float const titleHeight = ImGui::CalcTextSize(displayName.c_str()).y;
    drawClippedText(displayName, {textX, titleY}, textRight, kColorText);

    if (showCompat) {
        ImGui::SetWindowFontScale(kFontScaleCompatBadge);
        float const pillLocalX = width - kDetailsLayout.listItemHorizontalPadding - pillWidth;
        float const pillLocalY = kDetailsLayout.listTextVerticalPadding + (titleHeight - kCompatPillHeight) * 0.5f;
        drawCompatPill("##list-compat", replay, {pillLocalX, pillLocalY}, pillWidth);
    }

    ImGui::SetWindowFontScale(kFontScaleListMeta);
    float const metadataHeight = ImGui::CalcTextSize(worldName.c_str()).y;
    float const footerY        = itemMaximum.y - kDetailsLayout.listTextVerticalPadding - metadataHeight;
    float const worldY =
        ((titleY + titleHeight * 0.5f) + (footerY + metadataHeight * 0.5f)) * 0.5f - metadataHeight * 0.5f;
    drawClippedText(worldName, {textX, worldY + kTextOpticalOffsetY}, textRight, kColorTextDim);

    float const durationWidth = iconLabelWidth(ICON_CLOCK, duration);
    float const durationX = std::max(textX, itemMaximum.x - kDetailsLayout.listItemHorizontalPadding - durationWidth);
    drawIconTextLine(
        ICON_CALENDAR,
        modified,
        {textX, footerY},
        durationX - kDetailsLayout.footerGroupGap,
        kColorTextDim
    );
    drawIconTextLine(
        ICON_CLOCK,
        duration,
        {durationX, footerY},
        itemMaximum.x - kDetailsLayout.listItemHorizontalPadding,
        kColorTextDim
    );

    if (!replay.canOpen) {
        ImGui::GetWindowDrawList()->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            {itemMaximum.x - kDetailsLayout.listItemHorizontalPadding - 20.0f, titleY},
            kColorDanger,
            ICON_WARNING
        );
    }

    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::PopID();
}

void SelectReplayScreen::drawDetails() {
    ImVec2 const available      = ImGui::GetContentRegionAvail();
    float const  contentOriginX = ImGui::GetCursorPosX();
    float const  contentOriginY = ImGui::GetCursorPosY();
    float const  contentWidth   = std::max(0.0f, available.x - kContentLayout.horizontalMargin * 2.0f);
    float const  contentX =
        contentOriginX + std::max(kContentLayout.horizontalMargin, (available.x - contentWidth) * 0.5f);

    float const locationY = contentOriginY + kContentLayout.locationVerticalGap;
    ImGui::SetCursorPos({contentX, locationY});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorPanelBg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, kDetailsLayout.panelRounding);
    ImGui::BeginChild(
        "##details-location",
        {contentWidth, kContentLayout.locationHeight},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    ImGui::SetWindowFontScale(kFontScaleCardMeta);
    ImVec2 const      locationMinimum    = ImGui::GetWindowPos();
    float const       locationTextY      = locationMinimum.y + (kContentLayout.locationHeight - ImGui::GetFontSize()) * 0.5f;
    bool const        supportsRevealPath = ports::platformHost().traits().supportsRevealPath;
    std::string const replayPath         = playback::utils::PathUtils::getReplaysDir().generic_string();
    std::string const displayedLocation  = supportsRevealPath ? replayPath : friendlyReplaysLocationLabel();
    drawIconTextLine(
        ICON_OPEN,
        displayedLocation,
        {locationMinimum.x + 12.0f, locationTextY},
        locationMinimum.x + contentWidth - 12.0f,
        kColorTextDim
    );
    if (!supportsRevealPath && ImGui::IsWindowHovered()) {
        ImGui::SetTooltip("%s", replayPath.c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(kFontScaleBody);

    float const panelsY      = locationY + kContentLayout.locationHeight + kContentLayout.locationVerticalGap;
    float const panelsHeight = std::max(
        0.0f,
        available.y - kContentLayout.locationHeight - kContentLayout.locationVerticalGap * 2.0f
            - kContentLayout.bottomMargin
    );
    bool const stacked = contentWidth < kDetailsLayout.stackedBreakpoint;

    float listWidth   = contentWidth;
    float listHeight  = panelsHeight;
    float panelWidth  = contentWidth;
    float panelHeight = panelsHeight;
    float panelX      = contentX;
    float panelY      = panelsY;
    if (stacked) {
        float const preferredListHeight = std::clamp(
            panelsHeight * kDetailsLayout.stackedListHeightRatio,
            kDetailsLayout.stackedListMinHeight,
            kDetailsLayout.stackedListMaxHeight
        );
        float const maxListHeight = std::max(160.0f, panelsHeight - kDetailsLayout.panelGap - 320.0f);
        listHeight                = std::min(preferredListHeight, maxListHeight);
        panelHeight               = std::max(0.0f, panelsHeight - listHeight - kDetailsLayout.panelGap);
        panelY                    = panelsY + listHeight + kDetailsLayout.panelGap;
    } else {
        listWidth = std::clamp(
            contentWidth * kDetailsLayout.listWidthRatio,
            kDetailsLayout.listMinWidth,
            kDetailsLayout.listMaxWidth
        );
        panelX     = contentX + listWidth + kDetailsLayout.panelGap;
        panelWidth = std::max(0.0f, contentWidth - listWidth - kDetailsLayout.panelGap);
    }

    ImGui::SetCursorPos({contentX, panelsY});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorPanelBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kColorCardBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, kDetailsLayout.panelRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::BeginChild("##details-list", {listWidth, listHeight}, true, ImGuiWindowFlags_NoScrollbar);

    float const itemStride =
        kDetailsLayout.listItemHeight + kDetailsLayout.listItemGap + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    if (!mVisible.empty()) {
        // Clipper's trailing stride must not add a gap after the last item.
        ImGui::SetNextWindowContentSize({0.0f, (mVisible.size() - 1) * itemStride + kDetailsLayout.listItemHeight});
    }
    ImGui::BeginChild(
        "##details-list-scroll",
        {0.0f, -kDetailsLayout.listFooterHeight},
        false,
        ImGuiWindowFlags_NoScrollbar
    );
    if (mVisible.empty()) {
        ImGui::SetWindowFontScale(kFontScaleSmall);
        ImGui::TextDisabled("%s", "playback.replayBrowser.empty"_tr().c_str());
    } else {
        float const      itemWidth = ImGui::GetContentRegionAvail().x;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(mVisible.size()), itemStride);
        while (clipper.Step()) {
            for (int item = clipper.DisplayStart; item < clipper.DisplayEnd; ++item) {
                auto const visibleIndex = static_cast<std::size_t>(item);
                drawDetailsListItem(replays()[mVisible[visibleIndex]], visibleIndex, itemWidth);
                if (visibleIndex + 1 < mVisible.size()) ImGui::Dummy({0.0f, kDetailsLayout.listItemGap});
            }
        }
    }
    if (!mSelectedIds.empty() && ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && !ImGui::IsAnyItemHovered()) {
        mSelectedIds.clear();
        mSelectionAnchor.reset();
    }
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::SetWindowFontScale(kFontScaleListMeta);
    float const footerY = ImGui::GetCursorPosY()
                        + std::max(0.0f, (ImGui::GetContentRegionAvail().y - ImGui::GetFontSize()) * 0.5f)
                        + kTextOpticalOffsetY;
    ImGui::SetCursorPos({kDetailsLayout.listFooterPaddingX, footerY});
    ImGui::TextDisabled("%s", "playback.replayBrowser.fileCount"_tr(mVisible.size()).c_str());
    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImGui::SetCursorPos({panelX, panelY});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorPanelBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kColorCardBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, kDetailsLayout.panelRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::BeginChild("##details-panel", {panelWidth, panelHeight}, true, ImGuiWindowFlags_NoScrollbar);

    auto replay = selectedReplay();
    if (!replay) {
        float const panelW = ImGui::GetWindowWidth();
        float const panelH = ImGui::GetWindowHeight();
        ImGui::SetWindowFontScale(kFontScaleLarge);
        ImVec2 const iconSize = ImGui::CalcTextSize(ICON_FILE_VIDEO);
        float const  emptyY   = std::max(24.0f, panelH * 0.40f - iconSize.y);
        ImGui::SetCursorPos({std::max(0.0f, (panelW - iconSize.x) * 0.5f), emptyY});
        ImGui::TextDisabled("%s", ICON_FILE_VIDEO);

        ImGui::SetWindowFontScale(kFontScaleSmall);
        std::string const selectHint = "playback.replayBrowser.selectForDetails"_tr();
        ImVec2 const      hintSize   = ImGui::CalcTextSize(selectHint.c_str());
        ImGui::SetCursorPos({std::max(0.0f, (panelW - hintSize.x) * 0.5f), emptyY + iconSize.y + 14.0f});
        ImGui::TextDisabled("%s", selectHint.c_str());
    } else {
        auto const& selectedReplayEntry = **replay;
        float const panelW              = ImGui::GetWindowWidth();
        float const panelH              = ImGui::GetWindowHeight();
        float const dividerY            = panelH - effectiveDetailsActionAreaHeight();
        float const scrollWidth         = std::max(0.0f, panelW - kDetailsLayout.panelPadding * 2.0f);
        float const scrollHeight        = std::max(0.0f, dividerY - kDetailsLayout.panelPadding);

        ImGui::SetCursorPos({kDetailsLayout.panelPadding, kDetailsLayout.panelPadding});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::BeginChild("##details-scroll", {scrollWidth, scrollHeight}, false, ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();

        float const detailWidth = ImGui::GetContentRegionAvail().x;
        float const estimatedMetadataHeight =
            kDetailsLayout.metadataRowCount
                * (kDetailsLayout.detailMetadataFontSize + kDetailsLayout.metadataCellPaddingY * 2.0f)
            + kDetailsLayout.metadataWrapReserve;
        float const contentLimitedPreviewHeight = ImGui::GetWindowHeight() - kDetailsLayout.previewToMetadataGap
                                                - estimatedMetadataHeight - kDetailsLayout.detailContentBottomGap;
        float const ratioLimitedPreviewHeight = ImGui::GetWindowHeight() * kDetailsLayout.detailPreviewMaxHeightRatio;
        float const maxPreviewHeight          = std::max(
            kDetailsLayout.detailPreviewMinHeight,
            std::min(contentLimitedPreviewHeight, ratioLimitedPreviewHeight)
        );
        float const previewWidth  = std::min(detailWidth, maxPreviewHeight * kDetailsLayout.detailPreviewAspectRatio);
        float const previewHeight = previewWidth / kDetailsLayout.detailPreviewAspectRatio;
        float const previewX      = std::max(0.0f, (detailWidth - previewWidth) * 0.5f);
        ImGui::SetCursorPosX(previewX);
        ImVec2 const previewMinimum = ImGui::GetCursorScreenPos();
        drawPreview(selectedReplayEntry, {previewWidth, previewHeight}, 3.0f);
        ImVec2 const previewMaximum{previewMinimum.x + previewWidth, previewMinimum.y + previewHeight};
        ImGui::GetWindowDrawList()->AddRect(previewMinimum, previewMaximum, kColorCardBorder, 3.0f);
        ImGui::SetCursorPosX(0.0f);
        ImGui::Dummy({0.0f, kDetailsLayout.previewToMetadataGap});

        ImGui::SetWindowFontScale(kFontScaleSmall);
        ImGui::PushStyleVar(
            ImGuiStyleVar_CellPadding,
            {kDetailsLayout.metadataCellPaddingX, kDetailsLayout.metadataCellPaddingY}
        );
        ImGui::PushStyleColor(ImGuiCol_TableBorderStrong, kColorCardBorder);
        ImGui::PushStyleColor(ImGuiCol_TableBorderLight, kColorCardBorder);
        ImGui::PushStyleColor(ImGuiCol_TableRowBg, kColorCardBg);
        ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, kColorPanelBg);
        if (ImGui::BeginTable(
                "##metadata",
                2,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp
            )) {
            float const labelWidth =
                std::clamp(kDetailsLayout.metadataLabelWidth, 100.0f, std::max(100.0f, detailWidth * 0.32f));
            ImGui::TableSetupColumn("##metadata-key", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##metadata-value", ImGuiTableColumnFlags_WidthStretch);
            auto row = [](char const* label, std::string const& value, bool wrap = false) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled("%s", label);
                ImGui::TableSetColumnIndex(1);
                if (wrap) ImGui::TextWrapped("%s", value.c_str());
                else ImGui::TextUnformatted(value.c_str());
            };

            std::string fileFormat = selectedReplayEntry.path.extension().string();
            if (fileFormat.empty()) fileFormat = "playback.replayBrowser.unknown"_tr();
            row("playback.replayBrowser.field.name"_tr().c_str(), selectedReplayEntry.displayName());
            row("playback.replayBrowser.field.world"_tr().c_str(),
                selectedReplayEntry.worldName.empty() ? "playback.replayBrowser.unknown"_tr()
                                                      : selectedReplayEntry.worldName);
            row("playback.replayBrowser.field.duration"_tr().c_str(), formatDuration(selectedReplayEntry));
            row("playback.replayBrowser.field.modified"_tr().c_str(),
                formatModifiedTime(selectedReplayEntry.lastModified));
            row("playback.replayBrowser.field.fileSize"_tr().c_str(), formatSize(selectedReplayEntry.fileSize));
            row("playback.replayBrowser.field.fileFormat"_tr().c_str(), fileFormat);
            row(
                "playback.replayBrowser.compat.versionLabel"_tr().c_str(),
                selectedReplayEntry.gameVersion.empty() ? "playback.replayBrowser.unknown"_tr()
                                                        : selectedReplayEntry.gameVersion
            );
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextDisabled("%s", "playback.replayBrowser.compat.compatLabel"_tr().c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(compatModeColor(selectedReplayEntry.compatibilityMode)),
                "%s",
                compatModeLabel(selectedReplayEntry.compatibilityMode).c_str()
            );
            row("playback.replayBrowser.field.filePath"_tr().c_str(), selectedReplayEntry.path.string(), true);
            ImGui::EndTable();
        }
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar();

        if (!selectedReplayEntry.canOpen) {
            ImGui::Dummy({0.0f, 8.0f});
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(kColorDanger),
                "%s",
                "playback.replayBrowser.problemValue"_tr(selectedReplayEntry.problem).c_str()
            );
        }
        ImGui::SetWindowFontScale(kFontScaleBody);
        ImGui::EndChild();

        ImVec2 const panelMinimum = ImGui::GetWindowPos();
        ImGui::GetWindowDrawList()->AddLine(
            {panelMinimum.x + kDetailsLayout.panelPadding, panelMinimum.y + dividerY},
            {panelMinimum.x + panelW - kDetailsLayout.panelPadding, panelMinimum.y + dividerY},
            kColorCardBorder
        );

        float const controlHeight = effectiveControlHeight();
        float const buttonWidth   = std::max(
            0.0f,
            (panelW - kDetailsLayout.panelPadding * 2.0f - kDetailsLayout.actionButtonGap * 2.0f) / 3.0f
        );
        float const buttonY = dividerY + kDetailsLayout.panelPadding;
        ImGui::SetWindowFontScale(kFontScaleSmall);
        ImGui::SetCursorPos({kDetailsLayout.panelPadding, buttonY});
        ImGui::BeginDisabled(!selectedReplayEntry.canOpen);
        styleButton(true);
        if (ImGui::Button("playback.replayBrowser.action.open"_tr().c_str(), {buttonWidth, controlHeight})) {
            openSelected();
        }
        popButtonStyle();
        ImGui::SameLine(0.0f, kDetailsLayout.actionButtonGap);
        styleButton();
        if (ImGui::Button("playback.replayBrowser.action.edit"_tr().c_str(), {buttonWidth, controlHeight})) {
            openRenameDialog();
        }
        popButtonStyle();
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, kDetailsLayout.actionButtonGap);
        ImGui::PushStyleColor(ImGuiCol_Button, kColorDanger);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorDanger);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorDanger);
        if (ImGui::Button("playback.replayBrowser.action.delete"_tr().c_str(), {buttonWidth, controlHeight})) {
            mShowDeleteDialog = true;
        }
        ImGui::PopStyleColor(3);
    }

    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void SelectReplayScreen::drawActionBar() {
    auto        replay          = selectedReplay();
    float const actionBarHeight = effectiveActionBarHeight();
    float const controlHeight   = effectiveControlHeight();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColorPanelBg);
    ImGui::BeginChild("##actions", {0.0f, actionBarHeight}, false, ImGuiWindowFlags_NoScrollbar);

    float const  contentW   = ImGui::GetWindowWidth();
    ImVec2 const barMinimum = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(barMinimum, {barMinimum.x + contentW, barMinimum.y}, kColorCardBorder);

    std::uintmax_t selectedBytes{};
    for (auto const& item : replays()) {
        if (mSelectedIds.contains(item.replayId)) selectedBytes += item.fileSize;
    }
    std::string const summary =
        "playback.replayBrowser.selectedCount"_tr(mSelectedIds.size()) + "  ·  " + formatSize(selectedBytes);

    float const buttonWidth    = 140.0f;
    float const buttonGap      = 10.0f;
    float const groupWidth     = buttonWidth * 3.0f + buttonGap * 2.0f;
    float const buttonY        = (actionBarHeight - controlHeight) * 0.5f;
    float const availableWidth = ImGui::GetContentRegionAvail().x;
    float const contentOriginX = ImGui::GetCursorPosX();
    float const innerWidth     = std::max(0.0f, availableWidth - kScreenMargin * 2.0f);
    float const innerX         = contentOriginX + std::max(kScreenMargin, (availableWidth - innerWidth) * 0.5f);
    float const buttonX        = innerX + innerWidth - groupWidth;

    ImGui::SetWindowFontScale(kFontScaleSmall);
    drawClippedText(
        summary,
        {barMinimum.x + innerX, barMinimum.y + (actionBarHeight - ImGui::GetFontSize()) * 0.5f},
        barMinimum.x + buttonX - 24.0f,
        kColorText
    );
    ImGui::SetWindowFontScale(kFontScaleBody);
    ImGui::SetCursorPos({buttonX, buttonY});

    ImGui::BeginDisabled(!replay || !(*replay)->canOpen);
    ImGui::PushStyleColor(ImGuiCol_Button, kColorAccent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorAccentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorAccent);
    if (ImGui::Button("playback.replayBrowser.action.open"_tr().c_str(), {buttonWidth, controlHeight})) {
        openSelected();
    }
    ImGui::PopStyleColor(3);
    ImGui::SameLine(0.0f, buttonGap);
    styleButton();
    if (ImGui::Button("playback.replayBrowser.action.edit"_tr().c_str(), {buttonWidth, controlHeight})) {
        openRenameDialog();
    }
    popButtonStyle();
    ImGui::EndDisabled();
    ImGui::SameLine(0.0f, buttonGap);
    ImGui::PushStyleColor(ImGuiCol_Button, kColorDanger);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColorDanger);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColorDanger);
    if (ImGui::Button("playback.replayBrowser.action.delete"_tr().c_str(), {buttonWidth, controlHeight})) {
        mShowDeleteDialog = true;
    }
    ImGui::PopStyleColor(3);

    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void SelectReplayScreen::drawDeleteDialog() {
    namespace ui                   = playback::editor::ui;
    constexpr char const* deleteId = "##delete-replay";
    if (mShowDeleteDialog) ImGui::OpenPopup(deleteId);
    if (ui::beginMessageDialog(
            deleteId,
            ICON_DELETE,
            kColorDanger,
            "playback.replayBrowser.dialog.delete.title"_tr(),
            kFontScaleSmall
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
                playback::editor::ui::theme::kError,
                "playback.replayBrowser.dialog.operationFailed"_tr(),
                kFontScaleSmall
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
            kColorAccent,
            "playback.replayBrowser.dialog.rename.title"_tr(),
            kFontScaleSmall
        ))
        return;

    ui::dialogText("playback.replayBrowser.dialog.rename.description"_tr(), true);

    std::array<char, 256> buffer{};
    std::copy_n(mRenameBuffer.data(), std::min(mRenameBuffer.size(), buffer.size() - 1), buffer.data());
    ImGui::PushStyleColor(ImGuiCol_FrameBg, kColorButton);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, kColorButtonHover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, kColorButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, kColorText);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {12.0f, 10.0f});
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
