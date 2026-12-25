#include "playback/ui/gallery/ComponentGallery.h"

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/ThemeSpec.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/component/ListItem.h"
#include "playback/ui/component/SearchBar.h"
#include "playback/ui/component/Selection.h"
#include "playback/ui/component/Surface.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Painter.h"
#include "playback/ui/foundation/Icons.h"

#include <imgui.h>

#include <array>
#include <cstdio>
#include <string>

namespace playback::ui::gallery {

namespace {

char const* densityName(core::ui::Density density) noexcept {
    switch (density) {
    case core::ui::Density::Compact:
        return "Compact";
    case core::ui::Density::Comfortable:
        return "Comfortable";
    case core::ui::Density::Touch:
        return "Touch";
    }
    return "Compact";
}

void drawTopBanner() {
    auto const& context = ui::ctx();
    auto const& metrics = context.uiMetrics;
    auto const& theme   = context.theme;

    ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurface));
    ImGui::TextUnformatted("Playback UI Component Gallery");
    ImGui::PopStyleColor();

    float const gap = theme.dimens.spaceSm;

    std::string const layoutText(core::ui::layoutClassName(metrics.layoutClass));
    ui::statusBadge(layoutText, core::ui::ColorRole::Primary, ICON_GRID, false);
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge(densityName(metrics.density), core::ui::ColorRole::Tonal, nullptr, false);

    std::array<char, 64> metricsBuf{};
    std::snprintf(
        metricsBuf.data(),
        metricsBuf.size(),
        "dp=%.1f  hit=%.0fpx",
        static_cast<double>(theme.dp),
        static_cast<double>(metrics.minHitSizePx)
    );
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge(metricsBuf.data(), core::ui::ColorRole::Secondary, nullptr, false);

    if (ui::debugShowHitboxes()) {
        ImGui::SameLine(0.0f, gap);
        ui::statusBadge("Hitboxes ON", core::ui::ColorRole::Warning, ICON_EYE, true);
    }

    // StatusBadge semantic samples
    ui::statusBadge("Primary", core::ui::ColorRole::Primary, nullptr, true);
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge("Success", core::ui::ColorRole::Success, ICON_CHECK, true);
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge("Warning", core::ui::ColorRole::Warning, ICON_WARNING, true);
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge("Danger", core::ui::ColorRole::Danger, ICON_CLOSE, true);
    ImGui::SameLine(0.0f, gap);
    ui::statusBadge("Tonal", core::ui::ColorRole::Tonal, nullptr, false);
}

void drawSurfaceAndButtonsCard(GalleryState& state) {
    auto const& theme = ui::ctx().theme;
    float const u     = theme.unit();
    float const gap   = theme.dimens.spaceSm;

    ui::CardProps cardProps{};
    cardProps.title   = "Surface Ladder & Buttons";
    cardProps.icon    = ICON_SETTINGS;
    cardProps.surface = core::ui::SurfaceRole::Low;

    if (ui::beginCard("##card_surface_buttons", cardProps)) {
        // 5-step tonal surface ladder + Glass
        struct SwatchEntry {
            core::ui::SurfaceRole role;
            char const*           label;
        };
        static constexpr std::array<SwatchEntry, 6> kSwatches{
            {
             {core::ui::SurfaceRole::Lowest, "Lowest"},
             {core::ui::SurfaceRole::Low, "Low"},
             {core::ui::SurfaceRole::Default, "Default"},
             {core::ui::SurfaceRole::High, "High"},
             {core::ui::SurfaceRole::Highest, "Highest"},
             {core::ui::SurfaceRole::Glass, "Glass"},
             }
        };

        ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurfaceVariant));
        ImGui::TextUnformatted("Surface Ladder");
        ImGui::PopStyleColor();

        float const availW = ImGui::GetContentRegionAvail().x;
        float const swatchW =
            (availW - gap * static_cast<float>(kSwatches.size() - 1)) / static_cast<float>(kSwatches.size());
        float const  swatchH = 26.0f * u;
        ImVec2 const origin  = ImGui::GetCursorScreenPos();
        ImDrawList*  dl      = ImGui::GetWindowDrawList();

        for (size_t i = 0; i < kSwatches.size(); ++i) {
            float const           x = origin.x + static_cast<float>(i) * (swatchW + gap);
            core::ui::RectF const r{x, origin.y, swatchW, swatchH};
            if (kSwatches[i].role == core::ui::SurfaceRole::Glass) {
                ui::paintFrostedGlass(dl, r, theme.shapes.small, false);
            } else {
                ui::paintSurface(dl, r, kSwatches[i].role, theme.shapes.small, true);
            }
            ImVec2 const textSz = ImGui::CalcTextSize(kSwatches[i].label);
            float const  tx     = r.x + (r.w - textSz.x) * 0.5f;
            float const  ty     = r.y + (r.h - textSz.y) * 0.5f;
            dl->AddText(ImVec2(tx, ty), ui::toImU32(theme.colors.onSurface), kSwatches[i].label);
        }
        ImGui::Dummy(ImVec2(availW, swatchH + theme.dimens.spaceXs));

        // All 7 ButtonVariants + Disabled
        ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurfaceVariant));
        ImGui::TextUnformatted("Button Variants");
        ImGui::PopStyleColor();

        struct VariantSample {
            char const*       id;
            char const*       label;
            char const*       icon;
            ui::ButtonVariant variant;
            bool              enabled;
        };
        static constexpr std::array<VariantSample, 8> kVariants{
            {
             {"##btn_primary", "Primary", ICON_PLAY, ui::ButtonVariant::Primary, true},
             {"##btn_secondary", "Secondary", ICON_CAMERA, ui::ButtonVariant::Secondary, true},
             {"##btn_tonal", "Tonal", ICON_EXPORT, ui::ButtonVariant::Tonal, true},
             {"##btn_ghost", "Ghost", ICON_EYE, ui::ButtonVariant::Ghost, true},
             {"##btn_glass", "Glass", ICON_FILTER, ui::ButtonVariant::Glass, true},
             {"##btn_warning", "Warning", ICON_WARNING, ui::ButtonVariant::Warning, true},
             {"##btn_danger", "Danger", ICON_TRASH, ui::ButtonVariant::Danger, true},
             {"##btn_disabled", "Disabled", ICON_LOCK, ui::ButtonVariant::Secondary, false},
             }
        };

        for (size_t i = 0; i < kVariants.size(); ++i) {
            if (i > 0 && (i % 4) != 0) {
                ImGui::SameLine(0.0f, gap);
            }
            ui::ButtonProps bp{};
            bp.label   = kVariants[i].label;
            bp.icon    = kVariants[i].icon;
            bp.variant = kVariants[i].variant;
            bp.size    = core::ui::ButtonSize::Sm;
            bp.enabled = kVariants[i].enabled;
            ui::button(kVariants[i].id, bp);
        }

        // All 4 ButtonSizes
        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurfaceVariant));
        ImGui::TextUnformatted("Button Sizes & Icon Buttons");
        ImGui::PopStyleColor();

        struct SizeSample {
            char const*          id;
            char const*          label;
            core::ui::ButtonSize size;
        };
        static constexpr std::array<SizeSample, 4> kSizes{
            {
             {"##sz_xs", "Xs", core::ui::ButtonSize::Xs},
             {"##sz_sm", "Sm", core::ui::ButtonSize::Sm},
             {"##sz_md", "Md", core::ui::ButtonSize::Md},
             {"##sz_lg", "Lg", core::ui::ButtonSize::Lg},
             }
        };
        for (size_t i = 0; i < kSizes.size(); ++i) {
            if (i > 0) ImGui::SameLine(0.0f, gap);
            ui::ButtonProps bp{};
            bp.label   = kSizes[i].label;
            bp.variant = ui::ButtonVariant::Tonal;
            bp.size    = kSizes[i].size;
            ui::button(kSizes[i].id, bp);
        }

        ImGui::SameLine(0.0f, theme.dimens.spaceMd);
        ui::iconButton(
            "##ib_video",
            ICON_VIDEO,
            ui::ButtonProps{
                .variant   = ui::ButtonVariant::Secondary,
                .size      = core::ui::ButtonSize::Sm,
                .statusDot = core::ui::ColorRole::Primary,
                .tooltip   = "Video Track"
            }
        );
        ImGui::SameLine(0.0f, gap);
        ui::iconButton(
            "##ib_cam",
            ICON_CAMERA,
            ui::ButtonProps{
                .variant   = ui::ButtonVariant::Secondary,
                .size      = core::ui::ButtonSize::Sm,
                .statusDot = core::ui::ColorRole::Success,
                .tooltip   = "Camera Active"
            }
        );
        ImGui::SameLine(0.0f, gap);
        ui::iconButton(
            "##ib_warn",
            ICON_WARNING,
            ui::ButtonProps{
                .variant   = ui::ButtonVariant::Ghost,
                .size      = core::ui::ButtonSize::Sm,
                .statusDot = core::ui::ColorRole::Warning,
                .tooltip   = "Warning"
            }
        );
        ImGui::SameLine(0.0f, gap);
        ui::iconButton(
            "##ib_del",
            ICON_TRASH,
            ui::ButtonProps{
                .variant   = ui::ButtonVariant::Ghost,
                .size      = core::ui::ButtonSize::Sm,
                .statusDot = core::ui::ColorRole::Danger,
                .tooltip   = "Delete"
            }
        );

        // SegmentedControl
        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        static constexpr std::array<ui::SegmentItem, 3> kSegments{
            {
             {"Camera", ICON_CAMERA, nullptr, true},
             {"Timeline", ICON_CLOCK, nullptr, true},
             {"Export", ICON_EXPORT, nullptr, true},
             }
        };
        ui::segmentedControl("##gallery_segments", kSegments, state.selectedSegment, core::ui::ButtonSize::Sm, true);
    }
    ui::endCard();
}

void drawSearchAndSelectionCard(GalleryState& state) {
    auto const& theme = ui::ctx().theme;
    float const gap   = theme.dimens.spaceSm;

    ui::CardProps cardProps{};
    cardProps.title   = "SearchBar & Selection";
    cardProps.icon    = ICON_SEARCH;
    cardProps.surface = core::ui::SurfaceRole::Low;

    if (ui::beginCard("##card_search_selection", cardProps)) {
        ui::searchBar(
            "##gallery_search_populated",
            state.searchQuery,
            ui::SearchBarProps{.hint = "Search replays...", .clearable = true}
        );
        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        ui::searchBar(
            "##gallery_search_empty",
            state.emptySearchQuery,
            ui::SearchBarProps{.hint = "Filter by world or tag...", .clearable = true}
        );

        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurfaceVariant));
        ImGui::TextUnformatted("Filter Chips");
        ImGui::PopStyleColor();

        struct ChipSpec {
            char const*         id;
            char const*         label;
            core::ui::ColorRole dot;
            bool                enabled;
        };
        static constexpr std::array<ChipSpec, 4> kChips{
            {
             {"##chip_all", "All", core::ui::ColorRole::Primary, true},
             {"##chip_overworld", "Overworld", core::ui::ColorRole::None, true},
             {"##chip_nether", "Nether", core::ui::ColorRole::Warning, true},
             {"##chip_archived", "Archived", core::ui::ColorRole::None, false},
             }
        };
        for (size_t i = 0; i < kChips.size(); ++i) {
            if (i > 0) ImGui::SameLine(0.0f, gap);
            ui::ChipProps cp{};
            cp.label    = kChips[i].label;
            cp.selected = state.filterChips[i];
            cp.enabled  = kChips[i].enabled;
            cp.dotColor = kChips[i].dot;
            if (ui::filterChip(kChips[i].id, cp)) {
                state.filterChips[i] = !state.filterChips[i];
            }
        }

        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        ui::switchRow("##sw_on", "Auto Keyframe", state.switchOn);
        ui::switchRow("##sw_off", "Lock Camera Path", state.switchOff);
        ui::checkboxRow("##cb_checked", "Show Entity Paths", state.checkboxChecked);
        ui::checkboxRow("##cb_unchecked", "Mute Preview Audio", state.checkboxUnchecked);

        ui::SliderProps sp{};
        sp.label    = "Playback Speed";
        sp.minValue = 0.25f;
        sp.maxValue = 2.0f;
        sp.step     = 0.05f;
        sp.format   = "%.2fx";
        ui::sliderRow("##sl_speed", state.sliderValue, sp);
    }
    ui::endCard();
}

void drawListItemCard(GalleryState& state) {
    auto const& theme = ui::ctx().theme;

    ui::CardProps cardProps{};
    cardProps.title   = "Structured ListItem (Slot API)";
    cardProps.icon    = ICON_LIST;
    cardProps.surface = core::ui::SurfaceRole::Low;

    if (ui::beginCard("##card_list_items", cardProps)) {
        {
            ui::ListItemProps lp{};
            lp.selected    = (state.selectedListRow == 0);
            auto const res = ui::listItem(
                "##row_0",
                lp,
                ui::LabelContent{
                    .leadingIcon = ICON_VIDEO,
                    .title       = "Opening Pan",
                    .subtitle    = "00:00 - 00:40",
                    .leadingTint = core::ui::ColorRole::OnSurfaceVariant,
                }
            );
            if (res.clicked) state.selectedListRow = 0;
        }
        {
            ui::ListItemProps lp{};
            lp.selected    = (state.selectedListRow == 1);
            lp.accentBar   = true;
            auto const res = ui::listItem(
                "##row_1",
                lp,
                ui::LabelContent{
                    .leadingIcon = ICON_CAMERA,
                    .title       = "Hero Orbit",
                    .subtitle    = "Active camera track",
                    .leadingTint = core::ui::ColorRole::Primary,
                }
            );
            if (res.clicked) state.selectedListRow = 1;
        }
        {
            ui::ListItemProps lp{};
            lp.selected          = (state.selectedListRow == 2);
            lp.trailingReservePx = theme.dimens.buttonHeightXs + theme.dimens.spaceSm;
            auto const res       = ui::listItem(
                "##row_2",
                lp,
                ui::LabelContent{
                          .leadingIcon = ICON_WORLD,
                          .title       = "Survival Season 4",
                          .subtitle    = "1.26.20 Overworld",
                          .leadingTint = core::ui::ColorRole::Success,
                },
                [&](core::ui::RectF trailingRect) {
                    ImGui::SetCursorScreenPos(ImVec2(
                        trailingRect.x + (trailingRect.w - theme.dimens.buttonHeightXs) * 0.5f,
                        trailingRect.y + (trailingRect.h - theme.dimens.buttonHeightXs) * 0.5f
                    ));
                    ui::iconButton(
                        "##row_2_more",
                        ICON_MORE,
                        ui::ButtonProps{
                                  .variant = ui::ButtonVariant::Ghost,
                                  .size    = core::ui::ButtonSize::Xs,
                                  .tooltip = "More"
                        }
                    );
                }
            );
            if (res.clicked) state.selectedListRow = 2;
        }

        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
        ui::listItem(
            "##prop_res",
            ui::ListItemProps{},
            ui::PropertyContent{.label = "Resolution", .value = "1920 x 1080"}
        );
        ui::listItem("##prop_fps", ui::ListItemProps{}, ui::PropertyContent{.label = "Frame Rate", .value = "60 fps"});
    }
    ui::endCard();
}

void drawCollapsibleCard(GalleryState& state) {
    auto const& theme = ui::ctx().theme;

    ui::CardProps cardProps{};
    cardProps.title                   = "Collapsible Card";
    cardProps.icon                    = ICON_FILTER;
    cardProps.surface                 = core::ui::SurfaceRole::Low;
    cardProps.collapsible             = true;
    cardProps.defaultOpen             = true;
    cardProps.openState               = &state.collapsibleCardOpen;
    cardProps.headerTrailingReservePx = theme.dimens.buttonHeightXs + theme.dimens.spaceSm;

    ui::card(
        "##card_collapsible",
        cardProps,
        [&](core::ui::RectF trailingRect) {
            ImGui::SetCursorScreenPos(ImVec2(
                trailingRect.x + (trailingRect.w - theme.dimens.buttonHeightXs) * 0.5f,
                trailingRect.y + (trailingRect.h - theme.dimens.buttonHeightXs) * 0.5f
            ));
            ui::iconButton(
                "##card_reset_btn",
                ICON_RESET,
                ui::ButtonProps{
                    .variant = ui::ButtonVariant::Ghost,
                    .size    = core::ui::ButtonSize::Xs,
                    .tooltip = "Reset"
                }
            );
        },
        [&]() {
            ImGui::PushStyleColor(ImGuiCol_Text, ui::toImVec4(theme.colors.onSurfaceVariant));
            ImGui::TextWrapped("Concentric rounded surfaces, adaptive density, and unified pointer/touch hitboxes.");
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceXs));
            ui::button(
                "##collapsible_export",
                ui::ButtonProps{
                    .label   = "Export Preset",
                    .icon    = ICON_EXPORT,
                    .variant = ui::ButtonVariant::Tonal,
                    .size    = core::ui::ButtonSize::Sm
                }
            );
        }
    );
}

void drawFloatingCapsule(GalleryState& state, ImVec2 vpPos, ImVec2 vpSize) {
    auto const& theme  = ui::ctx().theme;
    float const margin = theme.dimens.spaceLg;
    float const innerH = theme.dimens.buttonHeightMd;
    float const gap    = theme.dimens.spaceXs;

    ui::CapsuleProps capProps{};
    capProps.surface           = core::ui::SurfaceRole::GlassElevated;
    capProps.paddingDp         = 6.0f;
    capProps.innerItemHeightPx = innerH;

    ImVec2 const anchor(vpPos.x + vpSize.x - margin, vpPos.y + vpSize.y - margin);
    if (ui::beginFrostedCapsule("##gallery_capsule", anchor, ImVec2(1.0f, 1.0f), capProps)) {
        struct CapItem {
            char const* id;
            char const* icon;
            char const* tip;
        };
        static constexpr std::array<CapItem, 4> kCapItems{
            {
             {"##cap_play", ICON_PLAY, "Play"},
             {"##cap_pause", ICON_PAUSE, "Pause"},
             {"##cap_kf", ICON_ADD_KEYFRAME, "Add Keyframe"},
             {"##cap_cfg", ICON_SETTINGS, "Settings"},
             }
        };
        for (size_t i = 0; i < kCapItems.size(); ++i) {
            if (i > 0) ImGui::SameLine(0.0f, gap);
            ui::ButtonProps bp{};
            bp.variant          = (state.capsuleActionIndex == static_cast<int>(i)) ? ui::ButtonVariant::Primary
                                                                                    : ui::ButtonVariant::Ghost;
            bp.size             = core::ui::ButtonSize::Md;
            bp.shape            = core::ui::ShapeRole::Pill;
            bp.selected         = (state.capsuleActionIndex == static_cast<int>(i));
            bp.explicitWidthPx  = innerH;
            bp.explicitHeightPx = innerH;
            bp.tooltip          = kCapItems[i].tip;
            if (ui::iconButton(kCapItems[i].id, kCapItems[i].icon, bp)) {
                state.capsuleActionIndex = static_cast<int>(i);
            }
        }
    }
    ui::endFrostedCapsule();
}

} // namespace

void drawComponentGallery(GalleryState& state) {
    auto const& context = ui::ctx();
    auto const& theme   = context.theme;
    auto const& dm      = context.displayMetrics;

    ImGuiViewport const* vp     = ImGui::GetMainViewport();
    ImVec2 const         vpPos  = vp ? vp->Pos : ImVec2(0.0f, 0.0f);
    ImVec2 const         vpSize = vp ? vp->Size : ImVec2(dm.framebufferWidth, dm.framebufferHeight);

    ImGui::SetNextWindowPos(vpPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vpSize, ImGuiCond_Always);

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::toImVec4(theme.colors.surfaceContainerLowest));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(theme.dimens.spaceMd, theme.dimens.spaceMd));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

    ImGuiWindowFlags const winFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (ImGui::Begin("##ComponentGalleryRoot", nullptr, winFlags)) {
        drawTopBanner();
        ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceSm));

        bool const  twoColumns    = (dm.logicalWidthDp() >= 720.0f);
        float const availW        = ImGui::GetContentRegionAvail().x;
        float const colGap        = theme.dimens.spaceMd;
        float const footerReserve = theme.dimens.buttonHeightMd + theme.dimens.spaceLg * 2.0f;

        if (twoColumns) {
            float const colW = (availW - colGap) * 0.5f;
            if (ImGui::BeginChild(
                    "##gallery_col_left",
                    ImVec2(colW, -footerReserve),
                    ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground
                )) {
                drawSurfaceAndButtonsCard(state);
                ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceSm));
                drawListItemCard(state);
                ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceLg));
            }
            ImGui::EndChild();

            ImGui::SameLine(0.0f, colGap);

            if (ImGui::BeginChild(
                    "##gallery_col_right",
                    ImVec2(colW, -footerReserve),
                    ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground
                )) {
                drawSearchAndSelectionCard(state);
                ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceSm));
                drawCollapsibleCard(state);
                ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceLg));
            }
            ImGui::EndChild();
        } else {
            drawSurfaceAndButtonsCard(state);
            ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceMd));
            drawSearchAndSelectionCard(state);
            ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceMd));
            drawListItemCard(state);
            ImGui::Dummy(ImVec2(0.0f, theme.dimens.spaceMd));
            drawCollapsibleCard(state);
            ImGui::Dummy(ImVec2(0.0f, footerReserve));
        }
    }
    ImGui::End();

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    drawFloatingCapsule(state, vpPos, vpSize);
}

} // namespace playback::ui::gallery
