#include "playback/ui/component/Selection.h"

#include "playback/ui/component/Overlay.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/icon/Icons.h"
#include "playback/ui/theme/Theme.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace playback::ui {

namespace {

[[nodiscard]] ImVec2 calcTextSizeSv(std::string_view text) {
    if (text.empty()) {
        return ImVec2(0.0f, ImGui::GetTextLineHeight());
    }
    return ImGui::CalcTextSize(text.data(), text.data() + text.size());
}

void drawTextClippedSv(
    ImDrawList*      dl,
    ImVec2           pos,
    ImVec2           clipMax,
    core::ui::Rgba8  color,
    std::string_view text
) {
    if (text.empty()) {
        return;
    }
    ImVec4 const clipRect(pos.x, pos.y - 2.0f, clipMax.x, clipMax.y + 2.0f);
    dl->AddText(
        ImGui::GetFont(),
        ImGui::GetFontSize(),
        pos,
        toImU32(color),
        text.data(),
        text.data() + text.size(),
        0.0f,
        &clipRect
    );
}

[[nodiscard]] core::ui::Rgba8 applyDisabledFg(core::ui::Rgba8 color, bool enabled) noexcept {
    return enabled ? color : color.withAlpha(core::ui::Palette::kDisabledFgAlpha);
}

[[nodiscard]] float snapSliderValue(float raw, SliderProps const& props) noexcept {
    float const lo = std::min(props.minValue, props.maxValue);
    float const hi = std::max(props.minValue, props.maxValue);
    float       v  = std::clamp(raw, lo, hi);
    if (props.step > 0.0f && !ImGui::GetIO().KeyShift) {
        float const steps = std::round((v - lo) / props.step);
        v                 = std::clamp(lo + steps * props.step, lo, hi);
    }
    return v;
}

} // namespace

bool switchRow(char const* id, std::string_view label, bool& value, bool enabled) {
    auto const& c     = ctx();
    auto const& theme = c.theme;
    float const u     = theme.unit();
    float const rowH  = std::max(theme.dimens.listItemHeight, 32.0f * u);
    float const rowW  = std::max(ImGui::GetContentRegionAvail().x, 1.0f);

    ImVec2 const          pos = ImGui::GetCursorScreenPos();
    core::ui::RectF const rowRect{pos.x, pos.y, rowW, rowH};

    InteractionOptions opts{};
    opts.enabled       = enabled;
    opts.advanceCursor = true;
    auto const res     = interact(id, rowRect, opts);

    bool changed = false;
    if (res.clicked && enabled) {
        value   = !value;
        changed = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (enabled && res.state != core::ui::InteractionState::None) {
        auto const hoverCol = theme.colors.applyInteractionState(
            core::ui::Rgba8{0, 0, 0, 0},
            theme.colors.onSurface,
            res.state
        );
        dl->AddRectFilled(
            ImVec2(rowRect.x, rowRect.y),
            ImVec2(rowRect.right(), rowRect.bottom()),
            toImU32(hoverCol),
            theme.shapes.small
        );
    }

    float const padX   = theme.dimens.spaceXs;
    float const trackW = 36.0f * u;
    float const trackH = 20.0f * u;
    float const trackX = rowRect.right() - padX - trackW;
    float const trackY = rowRect.y + (rowH - trackH) * 0.5f;

    float const t = animateFloat(ImGui::GetID(id), value ? 1.0f : 0.0f, 0.14f);

    core::ui::Rgba8 trackBg = value ? theme.colors.primary : theme.colors.surfaceContainerHighest;
    if (!enabled) {
        trackBg = trackBg.withAlpha(core::ui::Palette::kDisabledBgAlpha);
    } else if (res.state != core::ui::InteractionState::None) {
        trackBg = theme.colors.applyInteractionState(
            trackBg,
            value ? theme.colors.onPrimary : theme.colors.onSurface,
            res.state
        );
    }

    dl->AddRectFilled(
        ImVec2(trackX, trackY),
        ImVec2(trackX + trackW, trackY + trackH),
        toImU32(trackBg),
        trackH * 0.5f
    );
    if (!value) {
        dl->AddRect(
            ImVec2(trackX, trackY),
            ImVec2(trackX + trackW, trackY + trackH),
            toImU32(applyDisabledFg(theme.colors.outline, enabled)),
            trackH * 0.5f,
            0,
            1.0f * u
        );
    }

    float const minCx  = trackX + trackH * 0.5f;
    float const maxCx  = trackX + trackW - trackH * 0.5f;
    float const thumbX = minCx + (maxCx - minCx) * t;
    float const thumbY = trackY + trackH * 0.5f;
    float const thumbR = (6.0f + 1.5f * t) * u;
    auto const  thumbCol =
        applyDisabledFg(value ? theme.colors.onPrimary : theme.colors.onSurfaceVariant, enabled);
    dl->AddCircleFilled(ImVec2(thumbX, thumbY), thumbR, toImU32(thumbCol));

    float const textY = rowRect.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
    drawTextClippedSv(
        dl,
        ImVec2(rowRect.x + padX, textY),
        ImVec2(std::max(rowRect.x + padX, trackX - theme.dimens.spaceSm), rowRect.bottom()),
        applyDisabledFg(theme.colors.onSurface, enabled),
        label
    );

    return changed;
}

bool checkboxRow(char const* id, std::string_view label, bool& value, bool enabled) {
    auto const& c     = ctx();
    auto const& theme = c.theme;
    float const u     = theme.unit();
    float const rowH  = theme.dimens.listItemHeight;
    float const rowW  = std::max(ImGui::GetContentRegionAvail().x, 1.0f);

    ImVec2 const          pos = ImGui::GetCursorScreenPos();
    core::ui::RectF const rowRect{pos.x, pos.y, rowW, rowH};

    InteractionOptions opts{};
    opts.enabled       = enabled;
    opts.advanceCursor = true;
    auto const res     = interact(id, rowRect, opts);

    bool changed = false;
    if (res.clicked && enabled) {
        value   = !value;
        changed = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (enabled && res.state != core::ui::InteractionState::None) {
        auto const hoverCol = theme.colors.applyInteractionState(
            core::ui::Rgba8{0, 0, 0, 0},
            theme.colors.onSurface,
            res.state
        );
        dl->AddRectFilled(
            ImVec2(rowRect.x, rowRect.y),
            ImVec2(rowRect.right(), rowRect.bottom()),
            toImU32(hoverCol),
            theme.shapes.small
        );
    }

    float const padX = theme.dimens.spaceXs;
    float const boxS = 18.0f * u;
    float const boxX = rowRect.x + padX;
    float const boxY = rowRect.y + (rowH - boxS) * 0.5f;

    if (value) {
        core::ui::Rgba8 boxFill = theme.colors.primary;
        if (!enabled) {
            boxFill = boxFill.withAlpha(core::ui::Palette::kDisabledBgAlpha);
        } else if (res.state != core::ui::InteractionState::None) {
            boxFill = theme.colors.applyInteractionState(boxFill, theme.colors.onPrimary, res.state);
        }
        dl->AddRectFilled(
            ImVec2(boxX, boxY),
            ImVec2(boxX + boxS, boxY + boxS),
            toImU32(boxFill),
            theme.shapes.extraSmall
        );

        ImVec2 const iconSz = ImGui::CalcTextSize(ICON_CHECK);
        dl->AddText(
            ImVec2(boxX + (boxS - iconSz.x) * 0.5f, boxY + (boxS - iconSz.y) * 0.5f),
            toImU32(applyDisabledFg(theme.colors.onPrimary, enabled)),
            ICON_CHECK
        );
    } else {
        if (enabled && res.state != core::ui::InteractionState::None) {
            auto const hoverBox = theme.colors.applyInteractionState(
                theme.colors.surfaceContainerHighest,
                theme.colors.onSurface,
                res.state
            );
            dl->AddRectFilled(
                ImVec2(boxX, boxY),
                ImVec2(boxX + boxS, boxY + boxS),
                toImU32(hoverBox),
                theme.shapes.extraSmall
            );
        }
        dl->AddRect(
            ImVec2(boxX, boxY),
            ImVec2(boxX + boxS, boxY + boxS),
            toImU32(applyDisabledFg(theme.colors.outline, enabled)),
            theme.shapes.extraSmall,
            0,
            1.5f * u
        );
    }

    float const labelX = boxX + boxS + theme.dimens.spaceSm;
    float const textY  = rowRect.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
    drawTextClippedSv(
        dl,
        ImVec2(labelX, textY),
        ImVec2(std::max(labelX, rowRect.right() - padX), rowRect.bottom()),
        applyDisabledFg(theme.colors.onSurface, enabled),
        label
    );

    return changed;
}

bool filterChip(char const* id, ChipProps const& props) {
    auto const& c      = ctx();
    auto const& theme  = c.theme;
    float const u      = theme.unit();
    float const height = theme.dimens.buttonHeight(core::ui::ButtonSize::Xs);
    float const padX   = theme.dimens.spaceSm;
    float const gap    = theme.dimens.spaceXs;

    bool const   hasDot   = props.dotColor != core::ui::ColorRole::None;
    bool const   hasIcon  = props.icon != nullptr && props.icon[0] != '\0';
    bool const   hasLabel = !props.label.empty();
    float const  dotD     = 6.0f * u;
    ImVec2 const iconSz   = hasIcon ? ImGui::CalcTextSize(props.icon) : ImVec2(0.0f, 0.0f);
    ImVec2 const labelSz  = hasLabel ? calcTextSizeSv(props.label) : ImVec2(0.0f, 0.0f);

    float contentW = 0.0f;
    if (hasDot) {
        contentW += dotD;
    }
    if (hasIcon) {
        if (contentW > 0.0f) {
            contentW += gap;
        }
        contentW += iconSz.x;
    }
    if (hasLabel) {
        if (contentW > 0.0f) {
            contentW += gap;
        }
        contentW += labelSz.x;
    }

    float const           chipW = padX * 2.0f + contentW;
    ImVec2 const          pos   = ImGui::GetCursorScreenPos();
    core::ui::RectF const chipRect{pos.x, pos.y, chipW, height};

    InteractionOptions opts{};
    opts.enabled       = props.enabled;
    opts.advanceCursor = true;
    auto const res     = interact(id, chipRect, opts);

    core::ui::Rgba8 bg =
        props.selected ? theme.colors.primaryContainer : theme.colors.surfaceContainerHigh;
    core::ui::Rgba8 fg =
        props.selected ? theme.colors.onPrimaryContainer : theme.colors.onSurfaceVariant;
    core::ui::Rgba8 border = props.selected ? theme.colors.primary : theme.colors.outlineVariant;

    if (!props.enabled) {
        bg     = bg.withAlpha(core::ui::Palette::kDisabledBgAlpha);
        fg     = fg.withAlpha(core::ui::Palette::kDisabledFgAlpha);
        border = border.withAlpha(core::ui::Palette::kDisabledFgAlpha);
    } else if (res.state != core::ui::InteractionState::None) {
        bg = theme.colors.applyInteractionState(bg, fg, res.state);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(
        ImVec2(chipRect.x, chipRect.y),
        ImVec2(chipRect.right(), chipRect.bottom()),
        toImU32(bg),
        theme.shapes.small
    );
    dl->AddRect(
        ImVec2(chipRect.x, chipRect.y),
        ImVec2(chipRect.right(), chipRect.bottom()),
        toImU32(border),
        theme.shapes.small,
        0,
        1.0f * u
    );

    float cx = chipRect.x + padX;
    if (hasDot) {
        core::ui::Rgba8 dotCol = resolveColorRole(theme.colors, props.dotColor);
        if (!props.enabled) {
            dotCol = dotCol.withAlpha(core::ui::Palette::kDisabledFgAlpha);
        }
        dl->AddCircleFilled(
            ImVec2(cx + dotD * 0.5f, chipRect.y + height * 0.5f),
            dotD * 0.5f,
            toImU32(dotCol)
        );
        cx += dotD + gap;
    }
    if (hasIcon) {
        dl->AddText(
            ImVec2(cx, chipRect.y + (height - iconSz.y) * 0.5f),
            toImU32(fg),
            props.icon
        );
        cx += iconSz.x + gap;
    }
    if (hasLabel) {
        dl->AddText(
            ImVec2(cx, chipRect.y + (height - labelSz.y) * 0.5f),
            toImU32(fg),
            props.label.data(),
            props.label.data() + props.label.size()
        );
    }

    if (res.hovered && props.tooltip != nullptr && props.tooltip[0] != '\0') {
        tooltip(props.tooltip);
    }

    return res.clicked && props.enabled;
}

void statusBadge(
    std::string_view    text,
    core::ui::ColorRole tone,
    char const*         icon,
    bool                showDot
) {
    auto const& theme = ctx().theme;
    float const u     = theme.unit();
    float const padX  = theme.dimens.spaceSm;
    float const gap   = theme.dimens.spaceXs;

    bool const   hasIcon  = icon != nullptr && icon[0] != '\0';
    bool const   hasText  = !text.empty();
    float const  dotD     = 6.0f * u;
    ImVec2 const iconSz   = hasIcon ? ImGui::CalcTextSize(icon) : ImVec2(0.0f, 0.0f);
    ImVec2 const textSz   = hasText ? calcTextSizeSv(text) : ImVec2(0.0f, 0.0f);
    float const  badgeH   = std::max(ImGui::GetTextLineHeight() + 4.0f * u, 20.0f * u);

    float contentW = 0.0f;
    if (showDot) {
        contentW += dotD;
    }
    if (hasIcon) {
        if (contentW > 0.0f) {
            contentW += gap;
        }
        contentW += iconSz.x;
    }
    if (hasText) {
        if (contentW > 0.0f) {
            contentW += gap;
        }
        contentW += textSz.x;
    }

    float const badgeW = padX * 2.0f + contentW;
    ImVec2 const pos   = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(badgeW, badgeH));

    core::ui::Rgba8 const bg = resolveColorRole(theme.colors, tone);
    core::ui::Rgba8 const fg = resolveOnColorRole(theme.colors, tone);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(
        pos,
        ImVec2(pos.x + badgeW, pos.y + badgeH),
        toImU32(bg),
        badgeH * 0.5f
    );

    float cx = pos.x + padX;
    if (showDot) {
        dl->AddCircleFilled(
            ImVec2(cx + dotD * 0.5f, pos.y + badgeH * 0.5f),
            dotD * 0.5f,
            toImU32(fg)
        );
        cx += dotD + gap;
    }
    if (hasIcon) {
        dl->AddText(
            ImVec2(cx, pos.y + (badgeH - iconSz.y) * 0.5f),
            toImU32(fg),
            icon
        );
        cx += iconSz.x + gap;
    }
    if (hasText) {
        dl->AddText(
            ImVec2(cx, pos.y + (badgeH - textSz.y) * 0.5f),
            toImU32(fg),
            text.data(),
            text.data() + text.size()
        );
    }
}

bool sliderRow(char const* id, float& value, SliderProps const& props) {
    auto const& c     = ctx();
    auto const& theme = c.theme;
    float const u     = theme.unit();
    float const rowH  = std::max(theme.dimens.listItemHeight, 32.0f * u);
    float const rowW  = std::max(ImGui::GetContentRegionAvail().x, 1.0f);

    ImVec2 const pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    ImGui::Dummy(ImVec2(rowW, rowH));

    ImDrawList* dl    = ImGui::GetWindowDrawList();
    float const padX  = theme.dimens.spaceXs;
    float const gap   = theme.dimens.spaceSm;
    float const ctrlX = pos.x + rowW * 0.42f;
    float const ctrlW = std::max(pos.x + rowW - padX - ctrlX, 64.0f * u);

    float const textY = pos.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
    drawTextClippedSv(
        dl,
        ImVec2(pos.x + padX, textY),
        ImVec2(std::max(pos.x + padX, ctrlX - gap), pos.y + rowH),
        applyDisabledFg(theme.colors.onSurface, props.enabled),
        props.label
    );

    char        valueBuf[48]{};
    char const* fmt = (props.format != nullptr && props.format[0] != '\0') ? props.format : "%.2f";
    std::snprintf(valueBuf, sizeof(valueBuf), fmt, static_cast<double>(value));

    float const lo      = std::min(props.minValue, props.maxValue);
    float const hi      = std::max(props.minValue, props.maxValue);
    float const step    = props.step > 0.0f ? props.step : ((hi - lo) * 0.05f);
    bool        changed = false;

    if (c.uiMetrics.enableAntiDriftNumeric) {
        float const btnS  = std::min(rowH - 4.0f * u, 28.0f * u);
        float const btnY  = pos.y + (rowH - btnS) * 0.5f;
        float const pillW = std::max(ctrlW - btnS * 2.0f - gap * 2.0f, 40.0f * u);
        float const decX  = ctrlX;
        float const pillX = decX + btnS + gap;
        float const incX  = pillX + pillW + gap;

        auto drawStepper = [&](char const* btnId, float bx, char const* glyph) {
            core::ui::RectF const btnRect{bx, btnY, btnS, btnS};
            InteractionOptions    opts{};
            opts.enabled       = props.enabled;
            opts.allowRepeat   = true;
            opts.advanceCursor = false;
            auto const res     = interact(btnId, btnRect, opts);

            core::ui::Rgba8 bg = theme.colors.surfaceContainerHighest;
            core::ui::Rgba8 fg = theme.colors.onSurface;
            if (!props.enabled) {
                bg = bg.withAlpha(core::ui::Palette::kDisabledBgAlpha);
                fg = fg.withAlpha(core::ui::Palette::kDisabledFgAlpha);
            } else if (res.state != core::ui::InteractionState::None) {
                bg = theme.colors.applyInteractionState(bg, fg, res.state);
            }
            dl->AddRectFilled(
                ImVec2(btnRect.x, btnRect.y),
                ImVec2(btnRect.right(), btnRect.bottom()),
                toImU32(bg),
                theme.shapes.small
            );
            ImVec2 const gSz = ImGui::CalcTextSize(glyph);
            dl->AddText(
                ImVec2(btnRect.x + (btnS - gSz.x) * 0.5f, btnRect.y + (btnS - gSz.y) * 0.5f),
                toImU32(fg),
                glyph
            );
            return res.clicked && props.enabled;
        };

        if (drawStepper("##dec", decX, "-")) {
            float const next = std::clamp(value - step, lo, hi);
            if (next != value) {
                value   = next;
                changed = true;
            }
        }

        dl->AddRectFilled(
            ImVec2(pillX, btnY),
            ImVec2(pillX + pillW, btnY + btnS),
            toImU32(theme.colors.surfaceContainer),
            theme.shapes.small
        );
        ImVec2 const valSz = ImGui::CalcTextSize(valueBuf);
        dl->AddText(
            ImVec2(pillX + (pillW - valSz.x) * 0.5f, btnY + (btnS - valSz.y) * 0.5f),
            toImU32(applyDisabledFg(theme.colors.onSurface, props.enabled)),
            valueBuf
        );

        if (drawStepper("##inc", incX, ICON_ADD)) {
            float const next = std::clamp(value + step, lo, hi);
            if (next != value) {
                value   = next;
                changed = true;
            }
        }
    } else {
        ImVec2 const readoutSz = ImGui::CalcTextSize(valueBuf);
        float const  readoutW  = std::max(readoutSz.x, 42.0f * u);
        float const  trackW    = std::max(ctrlW - readoutW - gap, 40.0f * u);
        float const  trackH    = 4.0f * u;
        float const  trackY    = pos.y + (rowH - trackH) * 0.5f;

        core::ui::RectF const hitRect{ctrlX, pos.y, trackW, rowH};
        InteractionOptions    opts{};
        opts.enabled       = props.enabled;
        opts.advanceCursor = false;
        auto const res     = interact("##track", hitRect, opts);

        if (props.enabled && ImGui::IsItemActive() && hi > lo) {
            float const norm = std::clamp((ImGui::GetIO().MousePos.x - ctrlX) / trackW, 0.0f, 1.0f);
            float const next = snapSliderValue(lo + norm * (hi - lo), props);
            if (next != value) {
                value   = next;
                changed = true;
            }
        }

        float const norm   = (hi > lo) ? std::clamp((value - lo) / (hi - lo), 0.0f, 1.0f) : 0.0f;
        float const thumbX = ctrlX + norm * trackW;
        float const thumbY = pos.y + rowH * 0.5f;
        float const thumbR = (res.hovered || ImGui::IsItemActive()) ? (7.0f * u) : (5.5f * u);

        dl->AddRectFilled(
            ImVec2(ctrlX, trackY),
            ImVec2(ctrlX + trackW, trackY + trackH),
            toImU32(theme.colors.surfaceContainerHighest),
            trackH * 0.5f
        );
        if (norm > 0.0f) {
            auto const fillCol =
                props.enabled ? theme.colors.primary
                              : theme.colors.primary.withAlpha(core::ui::Palette::kDisabledBgAlpha);
            dl->AddRectFilled(
                ImVec2(ctrlX, trackY),
                ImVec2(thumbX, trackY + trackH),
                toImU32(fillCol),
                trackH * 0.5f
            );
        }

        dl->AddCircleFilled(
            ImVec2(thumbX, thumbY),
            thumbR,
            toImU32(applyDisabledFg(theme.colors.onPrimary, props.enabled))
        );
        dl->AddCircle(
            ImVec2(thumbX, thumbY),
            thumbR,
            toImU32(applyDisabledFg(theme.colors.primary, props.enabled)),
            0,
            1.5f * u
        );

        dl->AddText(
            ImVec2(ctrlX + trackW + gap, textY),
            toImU32(applyDisabledFg(theme.colors.onSurfaceVariant, props.enabled)),
            valueBuf
        );
    }

    ImGui::PopID();
    return changed;
}

} // namespace playback::ui
