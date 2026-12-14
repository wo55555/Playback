#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

#ifdef small
#pragma push_macro("small")
#undef small
#define PLAYBACK_RESTORE_SMALL_MACRO
#endif

namespace playback::core::ui {

struct Rgba8 {
    uint8_t r{0};
    uint8_t g{0};
    uint8_t b{0};
    uint8_t a{255};

    constexpr bool operator==(Rgba8 const&) const noexcept = default;

    [[nodiscard]] constexpr uint32_t toAbgr32() const noexcept {
        return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(g) << 8)
             | static_cast<uint32_t>(r);
    }

    [[nodiscard]] constexpr Rgba8 withAlphaByte(uint8_t alpha) const noexcept { return Rgba8{r, g, b, alpha}; }

    [[nodiscard]] constexpr Rgba8 withAlpha(float alpha01) const noexcept {
        float const clamped   = std::clamp(alpha01, 0.0f, 1.0f);
        auto const  alphaByte = static_cast<uint8_t>(clamped * 255.0f + 0.5f);
        return Rgba8{r, g, b, alphaByte};
    }

    [[nodiscard]] static constexpr Rgba8 blendOver(Rgba8 fg, Rgba8 bg, float fgOpacity) noexcept {
        float const t    = std::clamp(fgOpacity, 0.0f, 1.0f) * (static_cast<float>(fg.a) / 255.0f);
        float const inv  = 1.0f - t;
        auto const  outR = static_cast<uint8_t>(
            std::clamp(static_cast<float>(fg.r) * t + static_cast<float>(bg.r) * inv + 0.5f, 0.0f, 255.0f)
        );
        auto const outG = static_cast<uint8_t>(
            std::clamp(static_cast<float>(fg.g) * t + static_cast<float>(bg.g) * inv + 0.5f, 0.0f, 255.0f)
        );
        auto const outB = static_cast<uint8_t>(
            std::clamp(static_cast<float>(fg.b) * t + static_cast<float>(bg.b) * inv + 0.5f, 0.0f, 255.0f)
        );
        auto const outA =
            static_cast<uint8_t>(std::clamp(t * 255.0f + static_cast<float>(bg.a) * inv + 0.5f, 0.0f, 255.0f));
        return Rgba8{outR, outG, outB, outA};
    }
};

enum class ShapeRole : uint8_t { None, Xs, Sm, Md, Lg, Xl, Pill, Circle };
enum class SurfaceRole : uint8_t { Lowest, Low, Default, High, Highest, Glass, GlassElevated, Scrim };
enum class ColorRole : uint8_t {
    None,
    Primary,
    Secondary,
    Tonal,
    Success,
    Warning,
    Danger,
    OnSurface,
    OnSurfaceVariant
};
enum class InteractionState : uint8_t { None, Hover, Focus, Pressed, Dragged };
enum class ButtonSize : uint8_t { Xs, Sm, Md, Lg };

struct Palette {
    // Obsidian Craft raw reference colors
    static constexpr Rgba8 kSurfaceCanvas{0x0d, 0x0f, 0x13, 0xff};
    static constexpr Rgba8 kSurfaceBase{0x13, 0x16, 0x1c, 0xff};
    static constexpr Rgba8 kSurfaceRaised{0x19, 0x1d, 0x25, 0xff};
    static constexpr Rgba8 kSurfaceInteractive{0x20, 0x25, 0x2f, 0xff};
    static constexpr Rgba8 kSurfaceHover{0x28, 0x2f, 0x3c, 0xff};
    static constexpr Rgba8 kSurfaceActive{0x31, 0x39, 0x49, 0xff};

    static constexpr Rgba8 kGlassSurface{0x15, 0x19, 0x21, 0xec};
    static constexpr Rgba8 kGlassSurfaceElevated{0x1c, 0x21, 0x2b, 0xfa};
    static constexpr Rgba8 kScrim{0x05, 0x07, 0x0a, 0xaa};

    static constexpr Rgba8 kTextPrimary{0xee, 0xf1, 0xf6, 0xff};
    static constexpr Rgba8 kTextSecondary{0xa4, 0xad, 0xbd, 0xff};
    static constexpr Rgba8 kTextMuted{0x8d, 0x96, 0xa8, 0xff};

    static constexpr Rgba8 kAccent{0x25, 0x63, 0xeb, 0xff};
    static constexpr Rgba8 kPrimary = kAccent;
    static constexpr Rgba8 kOnPrimary{0xf8, 0xfa, 0xfc, 0xff};
    static constexpr Rgba8 kPrimaryContainer{0x1d, 0x3b, 0x6e, 0xff};
    static constexpr Rgba8 kOnPrimaryContainer{0xdb, 0xea, 0xfe, 0xff};

    static constexpr Rgba8 kSecondary{0x60, 0xa5, 0xfa, 0xff};
    static constexpr Rgba8 kOnSecondary{0x0d, 0x0f, 0x13, 0xff};
    static constexpr Rgba8 kSecondaryContainer{0x20, 0x25, 0x2f, 0xff};
    static constexpr Rgba8 kOnSecondaryContainer{0xee, 0xf1, 0xf6, 0xff};

    static constexpr Rgba8 kSuccess{0x66, 0xc8, 0x7a, 0xff};
    static constexpr Rgba8 kOnSuccess{0x0d, 0x0f, 0x13, 0xff};

    static constexpr Rgba8 kWarning{0xf2, 0xa3, 0x3c, 0xff};
    static constexpr Rgba8 kOnWarning{0x0d, 0x0f, 0x13, 0xff};
    static constexpr Rgba8 kWarningContainer{0x3d, 0x29, 0x0e, 0xff};
    static constexpr Rgba8 kOnWarningContainer{0xf6, 0xc1, 0x67, 0xff};

    static constexpr Rgba8 kDanger{0xf0, 0x60, 0x5c, 0xff};
    static constexpr Rgba8 kOnDanger{0xff, 0xff, 0xff, 0xff};
    static constexpr Rgba8 kDangerContainer{0x3c, 0x16, 0x18, 0xff};
    static constexpr Rgba8 kOnDangerContainer{0xf4, 0x7b, 0x7b, 0xff};

    static constexpr Rgba8 kDisabledSurface{0x1e, 0x25, 0x32, 0xff};
    static constexpr Rgba8 kOnDisabledSurface{0x7c, 0x87, 0x9b, 0xff};
    static constexpr Rgba8 kPlayheadWhite{0xf8, 0xfa, 0xfc, 0xff};
    static constexpr Rgba8 kSelectionGold{0xff, 0xd2, 0x3c, 0xff};
    static constexpr Rgba8 kExportRangeGold{0xf2, 0xb6, 0x32, 0xff};
    static constexpr Rgba8 kGapWarningAmber{0xf5, 0x9e, 0x0b, 0xff};
    static constexpr Rgba8 kCameraTrackBlue{0x3b, 0x82, 0xf6, 0xff};
    static constexpr Rgba8 kAudioTrackEmerald{0x34, 0xd3, 0x99, 0xff};

    static constexpr Rgba8 kBorderSubtle{0xff, 0xff, 0xff, 0x0e};
    static constexpr Rgba8 kBorder{0xff, 0xff, 0xff, 0x16};
    static constexpr Rgba8 kBorderStrong{0xff, 0xff, 0xff, 0x26};

    // 4dp / 8dp spacing constants
    static constexpr float kSpaceXs  = 4.0f;
    static constexpr float kSpaceSm  = 8.0f;
    static constexpr float kSpaceMd  = 12.0f;
    static constexpr float kSpaceLg  = 16.0f;
    static constexpr float kSpaceXl  = 24.0f;
    static constexpr float kSpace2xl = 32.0f;

    // M3 discrete radius constants
    static constexpr float kRadiusNone = 0.0f;
    static constexpr float kRadiusXs   = 4.0f;
    static constexpr float kRadiusSm   = 8.0f;
    static constexpr float kRadiusMd   = 12.0f;
    static constexpr float kRadiusLg   = 16.0f;
    static constexpr float kRadiusXl   = 24.0f;

    // M3 state overlay alphas
    static constexpr float kHoverOverlay    = 0.08f;
    static constexpr float kFocusOverlay    = 0.10f;
    static constexpr float kPressedOverlay  = 0.10f;
    static constexpr float kDraggedOverlay  = 0.16f;
    static constexpr float kDisabledBgAlpha = 0.12f;
    static constexpr float kDisabledFgAlpha = 0.38f;
};

struct ColorScheme {
    // 5-step tonal surface ladder (strictly ascending luminance)
    Rgba8 surfaceContainerLowest{};
    Rgba8 surfaceContainerLow{};
    Rgba8 surfaceContainer{};
    Rgba8 surfaceContainerHigh{};
    Rgba8 surfaceContainerHighest{};

    // Glass & Scrim
    Rgba8 glassSurface{};
    Rgba8 glassSurfaceElevated{};
    Rgba8 scrim{};

    // Semantic pairs
    Rgba8 primary{};
    Rgba8 onPrimary{};
    Rgba8 primaryContainer{};
    Rgba8 onPrimaryContainer{};

    Rgba8 secondary{};
    Rgba8 onSecondary{};
    Rgba8 secondaryContainer{};
    Rgba8 onSecondaryContainer{};

    Rgba8 warning{};
    Rgba8 onWarning{};
    Rgba8 warningContainer{};
    Rgba8 onWarningContainer{};

    Rgba8 danger{};
    Rgba8 onDanger{};
    Rgba8 dangerContainer{};
    Rgba8 onDangerContainer{};

    Rgba8 success{};
    Rgba8 onSuccess{};

    Rgba8 onSurface{};
    Rgba8 onSurfaceVariant{};
    Rgba8 onSurfaceMuted{};

    Rgba8 disabledSurface{};
    Rgba8 onDisabledSurface{};

    Rgba8 playheadWhite{};
    Rgba8 selectionGold{};
    Rgba8 exportRangeGold{};
    Rgba8 gapWarningAmber{};
    Rgba8 cameraTrackBlue{};
    Rgba8 audioTrackEmerald{};

    Rgba8 outline{};
    Rgba8 outlineVariant{};
    Rgba8 borderHairline{};

    [[nodiscard]] constexpr Rgba8 surfaceColor(SurfaceRole role) const noexcept {
        switch (role) {
        case SurfaceRole::Lowest:
            return surfaceContainerLowest;
        case SurfaceRole::Low:
            return surfaceContainerLow;
        case SurfaceRole::High:
            return surfaceContainerHigh;
        case SurfaceRole::Highest:
            return surfaceContainerHighest;
        case SurfaceRole::Glass:
            return glassSurface;
        case SurfaceRole::GlassElevated:
            return glassSurfaceElevated;
        case SurfaceRole::Scrim:
            return scrim;
        case SurfaceRole::Default:
        default:
            return surfaceContainer;
        }
    }

    [[nodiscard]] constexpr Rgba8 applyInteractionState(Rgba8 base, Rgba8 tint, InteractionState state) const noexcept {
        switch (state) {
        case InteractionState::Hover:
            return Rgba8::blendOver(tint, base, Palette::kHoverOverlay);
        case InteractionState::Focus:
            return Rgba8::blendOver(tint, base, Palette::kFocusOverlay);
        case InteractionState::Pressed:
            return Rgba8::blendOver(tint, base, Palette::kPressedOverlay);
        case InteractionState::Dragged:
            return Rgba8::blendOver(tint, base, Palette::kDraggedOverlay);
        case InteractionState::None:
        default:
            return base;
        }
    }
};

struct Shapes {
    float none{0.0f};
    float extraSmall{4.0f};
    float small{8.0f};
    float medium{12.0f};
    float large{16.0f};
    float extraLarge{24.0f};

    [[nodiscard]] constexpr float resolve(ShapeRole role, float boxHeightPx) const noexcept {
        switch (role) {
        case ShapeRole::None:
            return none;
        case ShapeRole::Xs:
            return extraSmall;
        case ShapeRole::Sm:
            return small;
        case ShapeRole::Md:
            return medium;
        case ShapeRole::Lg:
            return large;
        case ShapeRole::Xl:
            return extraLarge;
        case ShapeRole::Pill:
        case ShapeRole::Circle:
            return boxHeightPx > 0.0f ? (boxHeightPx * 0.5f) : 0.0f;
        default:
            return none;
        }
    }
};

struct Dimens {
    float spaceXs{4.0f};
    float spaceSm{8.0f};
    float spaceMd{12.0f};
    float spaceLg{16.0f};
    float spaceXl{24.0f};
    float space2xl{32.0f};

    float buttonHeightXs{24.0f};
    float buttonHeightSm{28.0f};
    float buttonHeightMd{34.0f};
    float buttonHeightLg{40.0f};

    float searchBarHeight{30.0f};
    float listItemHeight{28.0f};
    float cardPadding{12.0f};
    float capsulePadding{6.0f};
    float minHitSizePx{26.0f};

    [[nodiscard]] constexpr float buttonHeight(ButtonSize sz) const noexcept {
        switch (sz) {
        case ButtonSize::Xs:
            return buttonHeightXs;
        case ButtonSize::Sm:
            return buttonHeightSm;
        case ButtonSize::Lg:
            return buttonHeightLg;
        case ButtonSize::Md:
        default:
            return buttonHeightMd;
        }
    }
};

struct ThemeSpec {
    ColorScheme colors{};
    Shapes      shapes{};
    Dimens      dimens{};
    float       dp{1.0f};
    float       scale{1.0f};
    float       fontScale{1.0f};
    Density     density{Density::Compact};
    bool        touch{false};

    [[nodiscard]] constexpr float unit() const noexcept { return touch ? dp : scale; }
};

[[nodiscard]] constexpr ColorScheme obsidianDarkColorScheme() noexcept {
    ColorScheme scheme{};
    scheme.surfaceContainerLowest  = Palette::kSurfaceCanvas;
    scheme.surfaceContainerLow     = Palette::kSurfaceBase;
    scheme.surfaceContainer        = Palette::kSurfaceRaised;
    scheme.surfaceContainerHigh    = Palette::kSurfaceInteractive;
    scheme.surfaceContainerHighest = Palette::kSurfaceHover;

    scheme.glassSurface         = Palette::kGlassSurface;
    scheme.glassSurfaceElevated = Palette::kGlassSurfaceElevated;
    scheme.scrim                = Palette::kScrim;

    scheme.primary            = Palette::kPrimary;
    scheme.onPrimary          = Palette::kOnPrimary;
    scheme.primaryContainer   = Palette::kPrimaryContainer;
    scheme.onPrimaryContainer = Palette::kOnPrimaryContainer;

    scheme.secondary            = Palette::kSecondary;
    scheme.onSecondary          = Palette::kOnSecondary;
    scheme.secondaryContainer   = Palette::kSecondaryContainer;
    scheme.onSecondaryContainer = Palette::kOnSecondaryContainer;

    scheme.warning            = Palette::kWarning;
    scheme.onWarning          = Palette::kOnWarning;
    scheme.warningContainer   = Palette::kWarningContainer;
    scheme.onWarningContainer = Palette::kOnWarningContainer;

    scheme.danger            = Palette::kDanger;
    scheme.onDanger          = Palette::kOnDanger;
    scheme.dangerContainer   = Palette::kDangerContainer;
    scheme.onDangerContainer = Palette::kOnDangerContainer;

    scheme.success   = Palette::kSuccess;
    scheme.onSuccess = Palette::kOnSuccess;

    scheme.onSurface        = Palette::kTextPrimary;
    scheme.onSurfaceVariant = Palette::kTextSecondary;
    scheme.onSurfaceMuted   = Palette::kTextMuted;

    scheme.disabledSurface   = Palette::kDisabledSurface;
    scheme.onDisabledSurface = Palette::kOnDisabledSurface;

    scheme.playheadWhite     = Palette::kPlayheadWhite;
    scheme.selectionGold     = Palette::kSelectionGold;
    scheme.exportRangeGold   = Palette::kExportRangeGold;
    scheme.gapWarningAmber   = Palette::kGapWarningAmber;
    scheme.cameraTrackBlue   = Palette::kCameraTrackBlue;
    scheme.audioTrackEmerald = Palette::kAudioTrackEmerald;

    scheme.outline        = Palette::kBorderStrong;
    scheme.outlineVariant = Palette::kBorder;
    scheme.borderHairline = Palette::kBorderSubtle;
    return scheme;
}

[[nodiscard]] constexpr ThemeSpec buildThemeSpec(UiMetrics const& uiMetrics) noexcept {
    bool const  touch = uiMetrics.isTouch();
    float const dp    = uiMetrics.dpiScale > 0.25f ? uiMetrics.dpiScale : 1.0f;
    float const scale = uiMetrics.scale > 0.25f ? uiMetrics.scale : 1.0f;
    float const u     = touch ? dp : scale;

    ThemeSpec spec{};
    spec.colors    = obsidianDarkColorScheme();
    spec.dp        = dp;
    spec.scale     = scale;
    spec.fontScale = uiMetrics.fontScale;
    spec.density   = uiMetrics.density;
    spec.touch     = touch;

    spec.shapes.none       = Palette::kRadiusNone;
    spec.shapes.extraSmall = Palette::kRadiusXs * u;
    spec.shapes.small      = Palette::kRadiusSm * u;
    spec.shapes.medium     = Palette::kRadiusMd * u;
    spec.shapes.large      = Palette::kRadiusLg * u;
    spec.shapes.extraLarge = Palette::kRadiusXl * u;

    spec.dimens.spaceXs  = Palette::kSpaceXs * u;
    spec.dimens.spaceSm  = Palette::kSpaceSm * u;
    spec.dimens.spaceMd  = Palette::kSpaceMd * u;
    spec.dimens.spaceLg  = Palette::kSpaceLg * u;
    spec.dimens.spaceXl  = Palette::kSpaceXl * u;
    spec.dimens.space2xl = Palette::kSpace2xl * u;

    spec.dimens.buttonHeightXs = touch ? (32.0f * dp) : (24.0f * scale);
    spec.dimens.buttonHeightSm = touch ? (40.0f * dp) : (28.0f * scale);
    spec.dimens.buttonHeightMd = touch ? (44.0f * dp) : (34.0f * scale);
    spec.dimens.buttonHeightLg = touch ? (48.0f * dp) : (40.0f * scale);

    spec.dimens.searchBarHeight = touch ? (44.0f * dp) : (30.0f * scale);
    spec.dimens.listItemHeight  = touch ? (48.0f * dp) : (28.0f * scale);
    spec.dimens.cardPadding     = 12.0f * u;
    spec.dimens.capsulePadding  = 6.0f * u;
    spec.dimens.minHitSizePx    = touch ? (48.0f * dp) : (26.0f * scale);
    return spec;
}

#ifdef PLAYBACK_RESTORE_SMALL_MACRO
#pragma pop_macro("small")
#undef PLAYBACK_RESTORE_SMALL_MACRO
#endif

[[nodiscard]] constexpr float concentricInnerRadius(float outerRadius, float padding) noexcept {
    float const inner = outerRadius - (padding > 0.0f ? padding : 0.0f);
    return inner > 0.0f ? inner : 0.0f;
}

[[nodiscard]] constexpr float concentricOuterRadius(float innerRadius, float padding) noexcept {
    float const base = innerRadius > 0.0f ? innerRadius : 0.0f;
    float const pad  = padding > 0.0f ? padding : 0.0f;
    return base + pad;
}

[[nodiscard]] constexpr float resolveShapeRadius(ShapeRole role, float boxHeightPx, float unitScale) noexcept {
    float const u = unitScale > 0.0f ? unitScale : 1.0f;
    switch (role) {
    case ShapeRole::None:
        return Palette::kRadiusNone;
    case ShapeRole::Xs:
        return Palette::kRadiusXs * u;
    case ShapeRole::Sm:
        return Palette::kRadiusSm * u;
    case ShapeRole::Md:
        return Palette::kRadiusMd * u;
    case ShapeRole::Lg:
        return Palette::kRadiusLg * u;
    case ShapeRole::Xl:
        return Palette::kRadiusXl * u;
    case ShapeRole::Pill:
    case ShapeRole::Circle:
        return boxHeightPx > 0.0f ? (boxHeightPx * 0.5f) : 0.0f;
    default:
        return Palette::kRadiusNone;
    }
}

[[nodiscard]] constexpr RectF
expandTouchHitbox(RectF visualRect, float minHitSizePx, std::optional<RectF> clipBounds = std::nullopt) noexcept {
    if (visualRect.empty()) {
        return visualRect;
    }
    float const targetW = (minHitSizePx > visualRect.w) ? minHitSizePx : visualRect.w;
    float const targetH = (minHitSizePx > visualRect.h) ? minHitSizePx : visualRect.h;
    float const x       = visualRect.x - (targetW - visualRect.w) * 0.5f;
    float const y       = visualRect.y - (targetH - visualRect.h) * 0.5f;

    if (!clipBounds.has_value()) {
        return RectF{x, y, targetW, targetH};
    }

    RectF const& clip = *clipBounds;
    if (clip.empty()) {
        return RectF{};
    }

    float x0 = 0.0f;
    float w  = 0.0f;
    if (targetW >= clip.w) {
        x0 = clip.x;
        w  = clip.w;
    } else {
        x0 = std::clamp(x, clip.x, clip.right() - targetW);
        w  = targetW;
    }

    float y0 = 0.0f;
    float h  = 0.0f;
    if (targetH >= clip.h) {
        y0 = clip.y;
        h  = clip.h;
    } else {
        y0 = std::clamp(y, clip.y, clip.bottom() - targetH);
        h  = targetH;
    }

    return RectF{x0, y0, w, h};
}

} // namespace playback::core::ui
