#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"
#include "InspectorCards.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/EntityMenuModel.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/ui/component/SearchBar.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace details_detail;

namespace {

// Buttons side by side at the given widths, the selected one filled with the accent. A disabled segment is grayed;
// a non-null tip is shown on hover either way. Returns the clicked index, or -1.
int drawSegmentButtons(
    char const*                  id,
    std::span<std::string const> labels,
    std::span<float const>       widths,
    int                          selected,
    std::span<bool const>        disabled = {},
    std::span<char const* const> tips     = {}
) {
    float const gap     = 2.0f * metrics::scale();
    int         clicked = -1;
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, ImGui::GetStyle().FramePadding.y});
    for (size_t i = 0; i < labels.size(); ++i) {
        if (i > 0) ImGui::SameLine(0.0f, gap);
        bool const active = static_cast<int>(i) == selected;
        bool const off    = i < disabled.size() && disabled[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Button, active ? theme::kAccent : theme::kButtonSubtle);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? theme::kAccentHover : theme::kButtonSubtleHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, active ? theme::kAccent : theme::kButtonSubtleActive);
        ImGui::PushStyleColor(ImGuiCol_Text, active ? theme::kIconHighlight : theme::kText);
        ImGui::BeginDisabled(off);
        if (ImGui::Button(labels[i].c_str(), {widths[i], ImGui::GetFrameHeight()}) && !active) {
            clicked = static_cast<int>(i);
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor(4);
        if (i < tips.size() && tips[i] && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            drawSideTooltip(tips[i], ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        }
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return clicked;
}

// Shows text beside the last item while the pointer is over it, also when the item is disabled.
void drawDisabledItemTip(bool disabled, std::string const& text) {
    if (!disabled || !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) return;
    ImVec2 const min = ImGui::GetItemRectMin();
    ImVec2 const max = ImGui::GetItemRectMax();
    if (ImGui::IsMouseHoveringRect(min, max)) drawSideTooltip(text.c_str(), min, max);
}

[[nodiscard]] std::string foldAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

using entity_menu::WorldEntityKind;

struct WorldEntityRow {
    std::string     key;
    std::string     label;
    WorldEntityKind kind{WorldEntityKind::Other};
    bool            recorder{};
    bool            present{};
    // visuals::EntityFilterCategory, or -1 when unknown.
    int filter{-1};
    // Shown on hover; the recorder's key is empty, so it comes from the player view.
    std::string uuid;
};

[[nodiscard]] std::string worldPlayerLabel(state::ReplayPlayerView const& player) {
    if (!player.name.empty() && player.name != player.uuid) return player.name;
    return player.recorder ? "playback.refactorEditor.playerPicker.recorder"_tr()
                           : "playback.refactorEditor.playerPicker.unnamed"_tr();
}

// Players (recorder first), then mobs, then others; present entities nearest first, and hidden keys that are not
// present at the end of their kind. Those take the name last seen for them, if any. Entity labels end in a short id.
[[nodiscard]] std::vector<WorldEntityRow> buildWorldEntityRows(
    std::span<state::ReplayPlayerView const>                             players,
    std::span<state::ReplayEntityView const>                             entities,
    state::editing::model::SceneVisibility const&                        visibility,
    std::unordered_map<std::string, std::pair<std::string, bool>> const& seenEntities
) {
    std::vector<WorldEntityRow> rows;
    rows.reserve(players.size() + entities.size() + visibility.hiddenEntities.size());
    auto const playerKey = [](state::ReplayPlayerView const& player) {
        return player.recorder ? std::string{} : player.uuid;
    };
    std::unordered_set<std::string> listed;

    for (bool const recorderPass : {true, false}) {
        for (auto const& player : players) {
            if (!player.present || player.recorder != recorderPass) continue;
            std::string key = playerKey(player);
            if (!listed.insert(key).second) continue;
            rows.push_back({std::move(key), worldPlayerLabel(player), WorldEntityKind::Player, player.recorder, true});
            rows.back().uuid = player.uuid;
        }
    }
    // replayEntities is already ordered nearest first.
    for (auto const& entity : entities) {
        if (!listed.insert(entity.choice).second) continue;
        rows.push_back(
            {entity.choice,
             entity_menu::entityRowLabel(entity.label, entity.choice),
             entity.mob ? WorldEntityKind::Mob : WorldEntityKind::Other,
             false,
             true,
             static_cast<int>(entity.filter)}
        );
    }

    std::string_view const prefix = core::replay::EntityChoicePrefix;
    for (std::string const& key : visibility.hiddenEntities) {
        if (listed.contains(key)) continue;
        WorldEntityRow row;
        row.key      = key;
        row.recorder = key.empty();
        auto const player =
            std::ranges::find_if(players, [&](state::ReplayPlayerView const& p) { return playerKey(p) == key; });
        if (player != players.end()) {
            row.label = worldPlayerLabel(*player);
            row.kind  = WorldEntityKind::Player;
        } else if (auto const seen = seenEntities.find(key); seen != seenEntities.end()) {
            row.label = entity_menu::entityRowLabel(seen->second.first, key);
            row.kind  = seen->second.second ? WorldEntityKind::Mob : WorldEntityKind::Other;
        } else if (key.starts_with(prefix)) {
            std::string const shortId = entity_menu::entityShortId(key);
            row.label                 = "playback.refactorEditor.world.entityFallback"_tr(
                shortId.empty() ? key.substr(prefix.size()) : shortId
            );
            row.kind = WorldEntityKind::Other;
        } else {
            row.label = key.empty() ? "playback.refactorEditor.playerPicker.recorder"_tr() : key;
            row.kind  = WorldEntityKind::Player;
        }
        rows.push_back(std::move(row));
    }
    for (auto& row : rows) {
        if (row.kind == WorldEntityKind::Player) row.filter = static_cast<int>(visuals::EntityFilterCategory::Players);
    }
    std::ranges::stable_sort(rows, [](WorldEntityRow const& a, WorldEntityRow const& b) {
        return entity_menu::worldEntityRowBefore(a.kind, a.recorder, a.present, b.kind, b.recorder, b.present);
    });
    return rows;
}

// A disabled eye is grayed at 40%.
void drawEyeToggle(ImVec2 min, float size, bool hidden, bool hovered, bool disabled = false) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    if (hovered)
        drawList->AddRectFilled(min, {min.x + size, min.y + size}, theme::kButtonHover, 3.0f * metrics::scale());
    ImU32 color = hidden ? theme::kTextDim : (hovered ? theme::kIconActive : theme::kIconInactive);
    if (disabled) color = theme::withAlpha(color, 0x66);
    widgets::drawIconCentred(drawList, hidden ? ICON_HIDE : ICON_EYE, min, size, color);
}

// Same look as widgets::hoverTooltip, but anchored left of (or above) a control at the panel's right edge.

} // namespace

void DetailsPanel::drawWorldPage(EditorFrameContext const& ctx) {
    auto const*                      scene    = state::editing::ClipOps::activeScene(*ctx.state.project);
    std::string const                affects  = "playback.refactorEditor.world.affects"_tr();
    std::string const                subtitle = scene && !scene->name.empty() ? scene->name + " · " + affects : affects;
    property::InspectorHeaderOptions headerOpts{};
    property::beginInspector("playback.refactorEditor.inspector.world"_tr(), subtitle, headerOpts);

    // An export renders what these say, so they stay put while one is running.
    bool const exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
    ImGui::BeginDisabled(exportActive);

    drawWorldEntitiesCard(ctx);
    drawWorldRenderFilterCard(ctx);
    if (mScrollToEnvironment > 0) {
        // Kept for a few frames: on the first visit the cards above are new child windows that take their height a
        // frame late, so the card moves down and the scroll range is short until they have.
        float const target = std::max(0.0f, ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y);
        float const scroll = ImGui::GetScrollY();
        bool const  landed = std::abs(target - mScrollToEnvironmentY) < 0.5f
                         && std::abs(scroll - std::min(target, ImGui::GetScrollMaxY())) < 1.0f;
        mScrollToEnvironmentY = target;
        if (landed) {
            mScrollToEnvironment = 0;
        } else {
            ImGui::SetScrollY(target);
            --mScrollToEnvironment;
        }
    }
    drawWorldEnvironmentCard(ctx);
    drawWorldHudCard(ctx);

    std::string const audioTitle = "playback.refactorEditor.inspector.previewAudio"_tr();
    if (beginCollapsibleCard({"##card-world-audio", audioTitle.c_str()}, mWorldAudioOpen)) {
        bool muted = ctx.ui.previewAudio.muted;
        if (ImGui::Checkbox(("playback.refactorEditor.inspector.previewMute"_tr() + "##set-mute").c_str(), &muted))
            ctx.dispatch(state::editor::actions::SetPreviewAudioMuted{muted});

        ImGui::BeginDisabled(muted);
        float percent     = ctx.ui.previewAudio.volume * 100.0f;
        bool  volumeEnded = false;
        if (property::numericSliderRow(
                "##set-preview-volume",
                "playback.refactorEditor.inspector.previewVolume"_tr().c_str(),
                &percent,
                0.0f,
                100.0f,
                5.0f,
                "%.0f%%",
                100.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &volumeEnded
            )) {
            ctx.dispatch(state::editor::actions::SetPreviewAudioVolume{percent / 100.0f, volumeEnded});
        } else if (volumeEnded) {
            ctx.dispatch(state::editor::actions::SetPreviewAudioVolume{percent / 100.0f, true});
        }
        ImGui::EndDisabled();

        bool silent = ctx.ui.previewAudio.silentWhilePaused;
        if (ImGui::Checkbox(
                ("playback.refactorEditor.inspector.previewSilentPaused"_tr() + "##set-silent-paused").c_str(),
                &silent
            ))
            ctx.dispatch(state::editor::actions::SetPreviewSilentWhilePaused{silent});
        widgets::itemTooltip("playback.refactorEditor.inspector.previewSilentPausedHint"_tr().c_str());
        drawWrappedHint("playback.refactorEditor.inspector.previewAudioHint"_tr());
        endCollapsibleCard();
    }

    ImGui::EndDisabled();
}

void DetailsPanel::drawWorldEntitiesCard(EditorFrameContext const& ctx) {
    auto const& visibility = ctx.state.project->visibility;
    auto const  rows =
        buildWorldEntityRows(ctx.state.replayPlayers, ctx.state.replayEntities, visibility, mSeenEntities);
    bool const empty = rows.empty();

    std::string const   title   = "playback.refactorEditor.world.entities"_tr();
    std::string const   showAll = "playback.refactorEditor.world.showAll"_tr();
    bool                showAllClicked{};
    CollapsibleCardSpec spec{"##card-world-entities", title.c_str(), std::to_string(rows.size())};
    spec.actionLabel                = showAll.c_str();
    spec.actionEnabled              = !visibility.hiddenEntities.empty();
    std::string const nothingHidden = "playback.refactorEditor.world.whyNothingHidden"_tr();
    spec.actionDisabledTooltip      = nothingHidden.c_str();
    bool const open                 = beginCollapsibleCard(spec, mWorldEntitiesOpen, &showAllClicked);
    if (showAllClicked) ctx.submitAction({EditorActionType::ShowAllEntities});
    if (!open) return;

    float const       scale        = metrics::scale();
    std::string const emptyReason  = "playback.refactorEditor.world.whyNoEntities"_tr();
    auto const        emptyTooltip = [&] {
        if (empty && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            drawSideTooltip(emptyReason.c_str(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    };
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
    ImGui::BeginDisabled(empty);
    std::string const searchHint = "playback.refactorEditor.world.search"_tr();
    std::string       searchQuery(mWorldEntitySearch.data());
    if (playback::ui::searchBar(
            "##world-entity-search",
            searchQuery,
            {
                .hint     = searchHint,
                .heightPx = ImGui::GetFrameHeight(),
                .enabled  = !empty,
            }
        )) {
        std::snprintf(mWorldEntitySearch.data(), mWorldEntitySearch.size(), "%s", searchQuery.c_str());
    }
    emptyTooltip();

    std::string const                  query = foldAscii(mWorldEntitySearch.data());
    std::vector<WorldEntityRow const*> matched;
    matched.reserve(rows.size());
    std::array<size_t, 4> counts{};
    for (auto const& row : rows) {
        if (!entity_menu::entityRowMatches(foldAscii(row.label), row.key, query)) continue;
        matched.push_back(&row);
        ++counts[0];
        ++counts[static_cast<size_t>(row.kind) + 1];
    }

    std::array const chipLabels{
        "playback.refactorEditor.world.filterAll"_tr(),
        "playback.refactorEditor.world.filterPlayers"_tr(),
        "playback.refactorEditor.world.filterMobs"_tr(),
        "playback.refactorEditor.world.filterOther"_tr(),
    };
    {
        float const                chipH   = std::round(ImGui::GetFontSize() + 6.0f * scale);
        float const                chipPad = 7.0f * scale;
        float const                gap     = 4.0f * scale;
        float const                spacing = 4.0f * scale;
        std::array<std::string, 4> countText;
        std::array<float, 4>       natural{};
        for (size_t i = 0; i < chipLabels.size(); ++i) {
            countText[i] = std::to_string(counts[i]);
            natural[i]   = std::round(
                ImGui::CalcTextSize(chipLabels[i].c_str()).x + gap + ImGui::CalcTextSize(countText[i].c_str()).x
                + chipPad * 2.0f
            );
        }
        float const  availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        auto const   layout   = entity_menu::layoutFilterChips(natural, availW, spacing);
        ImVec2 const origin   = ImGui::GetCursorScreenPos();
        ImDrawList*  chipDl   = ImGui::GetWindowDrawList();
        float const  round    = theme::kButtonRounding * scale;
        int          rowsUsed = 1;
        ImGui::PushID("world-entity-filter");
        for (size_t i = 0; i < chipLabels.size(); ++i) {
            auto const&  place = layout[i];
            ImVec2 const min{origin.x + place.x, origin.y + static_cast<float>(place.row) * (chipH + spacing)};
            ImVec2 const max{min.x + place.width, min.y + chipH};
            rowsUsed = std::max(rowsUsed, place.row + 1);
            ImGui::SetCursorScreenPos(min);
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::InvisibleButton("##chip", {place.width, chipH})) mWorldEntityFilter = static_cast<int>(i);
            ImGui::PopID();
            bool const hovered  = !empty && ImGui::IsItemHovered();
            bool const selected = mWorldEntityFilter == static_cast<int>(i);
            emptyTooltip();
            int const   alpha = empty ? 0x66 : 0xff;
            ImU32 const fill  = selected ? theme::withAlpha(theme::kAccent, hovered ? 0x4c : 0x33)
                              : hovered  ? theme::kButtonHover
                                         : theme::kButtonSubtle;
            chipDl->AddRectFilled(min, max, fill, round);
            chipDl->AddRect(
                min,
                max,
                theme::withAlpha(selected ? theme::kAccent : theme::kButtonSubtleBorder, alpha),
                round
            );
            float const labelW = ImGui::CalcTextSize(chipLabels[i].c_str()).x;
            float const textW  = labelW + gap + ImGui::CalcTextSize(countText[i].c_str()).x;
            float const textX  = std::round(min.x + std::max(chipPad, (place.width - textW) * 0.5f));
            float const textY  = min.y + std::floor((chipH - ImGui::GetFontSize()) * 0.5f);
            chipDl->PushClipRect(min, max, true);
            chipDl->AddText({textX, textY}, theme::withAlpha(theme::kText, alpha), chipLabels[i].c_str());
            chipDl->AddText(
                {textX + labelW + gap, textY},
                theme::withAlpha(theme::kTextDim, empty ? 0x66 : 0xff),
                countText[i].c_str()
            );
            chipDl->PopClipRect();
        }
        ImGui::PopID();
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy({availW, static_cast<float>(rowsUsed) * chipH + static_cast<float>(rowsUsed - 1) * spacing});
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar();

    if (empty) {
        drawWrappedHint("playback.refactorEditor.world.entitiesEmpty"_tr());
        endCollapsibleCard();
        return;
    }

    std::vector<WorldEntityRow const*> listed;
    listed.reserve(matched.size());
    for (auto const* row : matched) {
        if (mWorldEntityFilter == 0 || static_cast<int>(row->kind) + 1 == mWorldEntityFilter) listed.push_back(row);
    }

    if (listed.empty()) {
        ImGui::TextDisabled("%s", "playback.refactorEditor.world.noMatches"_tr().c_str());
    } else {
        float const       rowH          = std::round(ImGui::GetFontSize() + 8.0f * scale);
        int const         rowCount      = static_cast<int>(listed.size());
        std::string const recorder      = "playback.refactorEditor.world.recorderTag"_tr();
        std::string const absent        = "playback.refactorEditor.world.absentTag"_tr();
        std::string const showTip       = "playback.refactorEditor.world.showEntity"_tr();
        std::string const hideTip       = "playback.refactorEditor.world.hideEntity"_tr();
        std::string const followTip     = "playback.refactorEditor.world.followEntity"_tr();
        std::string const moveTip       = "playback.refactorEditor.world.teleportEntity"_tr();
        bool const        exportActive  = exporting::isExportActive(ctx.state.exportStatus.state);
        std::string const subjectChoice = ctx.state.followingRecordedPlayer ? ctx.state.replaySubjectChoice : "";
        float const       minNameW      = ImGui::CalcTextSize("wo55\xE2\x80\xA6").x;
        using Visibility                = state::editing::model::SceneVisibility;
        struct RowFilter {
            bool Visibility::* flag;
            char const*        key;
        };
        // Indexed by visuals::EntityFilterCategory.
        static constexpr std::array kRowFilters{
            RowFilter{&Visibility::hidePlayers,       "playback.refactorEditor.world.filter.players"      },
            RowFilter{&Visibility::hideHostileMobs,   "playback.refactorEditor.world.filter.hostileMobs"  },
            RowFilter{&Visibility::hidePassiveMobs,   "playback.refactorEditor.world.filter.passiveMobs"  },
            RowFilter{&Visibility::hideItemDrops,     "playback.refactorEditor.world.filter.itemDrops"    },
            RowFilter{&Visibility::hideXpOrbs,        "playback.refactorEditor.world.filter.xpOrbs"       },
            RowFilter{&Visibility::hideProjectiles,   "playback.refactorEditor.world.filter.projectiles"  },
            RowFilter{&Visibility::hideOtherEntities, "playback.refactorEditor.world.filter.otherEntities"},
        };
        float const listHeight = rowH * static_cast<float>(std::min(rowCount, 10));
        ImGui::BeginChild("##world-entity-list", {-FLT_MIN, listHeight});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
        ImDrawList*      drawList = ImGui::GetWindowDrawList();
        ImGuiListClipper clipper;
        clipper.Begin(rowCount, rowH);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                auto const&  row    = *listed[static_cast<size_t>(i)];
                bool const   hidden = visibility.isHidden(row.key);
                ImVec2 const min    = ImGui::GetCursorScreenPos();
                float const  width  = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                ImVec2 const max{min.x + width, min.y + rowH};
                ImVec2 const eyeMin{max.x - rowH, min.y};
                // A category turned off in the render filter is not drawn, whatever the row's own eye says.
                char const* filterKey = nullptr;
                if (row.filter >= 0 && static_cast<size_t>(row.filter) < kRowFilters.size()) {
                    auto const& filter = kRowFilters[static_cast<size_t>(row.filter)];
                    if (visibility.*filter.flag) filterKey = filter.key;
                }
                bool const filteredOut = filterKey != nullptr;
                bool const dim         = hidden || filteredOut;

                ImGui::PushID(i);
                ImGui::SetCursorScreenPos(eyeMin);
                ImGui::BeginDisabled(filteredOut);
                bool const toggled = ImGui::InvisibleButton("##eye", {rowH, rowH}) && !filteredOut;
                ImGui::EndDisabled();
                bool const eyeHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
                if (eyeHovered) {
                    std::string const tip =
                        filteredOut
                            ? "playback.refactorEditor.world.filteredOutTip"_tr(playback::i18n::lookup(filterKey))
                            : (hidden ? showTip : hideTip);
                    drawSideTooltip(tip.c_str(), eyeMin, {max.x, max.y});
                }
                if (toggled) {
                    EditorAction action{EditorActionType::SetEntityHidden};
                    action.entityKeys = {row.key};
                    action.value      = !hidden;
                    ctx.submitAction(std::move(action));
                }

                // A pressed row button is the active item, which would otherwise end the hover and drop the button.
                bool const rowHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
                                     && ImGui::IsMouseHoveringRect(min, max);
                if (rowHovered) drawList->AddRectFilled(min, max, theme::kRowHighlight, 3.0f * scale);

                // Follow and move-camera buttons appear on hover, and stay on the row the camera follows.
                bool const        isSubject   = ctx.state.followingRecordedPlayer && subjectChoice == row.key;
                bool const        showActions = rowHovered || isSubject;
                ImVec2 const      followMin{eyeMin.x - rowH * 2.0f, min.y};
                ImVec2 const      moveMin{eyeMin.x - rowH, min.y};
                float const       textRight   = (showActions ? followMin.x : eyeMin.x) - 4.0f * scale;
                auto const        actionState = entity_menu::rowButtonState(row.present, exportActive);
                std::string const reason =
                    actionState.reasonKey.empty() ? std::string{} : playback::i18n::lookup(actionState.reasonKey);
                auto const rowButton =
                    [&](char const* id, ImVec2 buttonMin, char const*, bool on, std::string const& tip) {
                        ImGui::SetCursorScreenPos(buttonMin);
                        ImGui::BeginDisabled(!actionState.enabled);
                        bool const clicked = ImGui::InvisibleButton(id, {rowH, rowH});
                        ImGui::EndDisabled();
                        bool const   hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
                        ImVec2 const buttonMax{buttonMin.x + rowH, buttonMin.y + rowH};
                        if (hovered)
                            drawSideTooltip((actionState.enabled ? tip : reason).c_str(), buttonMin, buttonMax);
                        if (hovered && actionState.enabled) {
                            drawList->AddRectFilled(buttonMin, buttonMax, theme::kButtonHover, 3.0f * scale);
                        }
                        ImU32 colour = on ? theme::kAccent : (hovered ? theme::kIconActive : theme::kIconInactive);
                        if (!actionState.enabled) colour = theme::withAlpha(colour, 0x66);
                        return std::pair{clicked && actionState.enabled, colour};
                    };
                std::optional<ImU32> followColour;
                std::optional<ImU32> moveColour;
                if (showActions) {
                    auto const [followClicked, followIcon] =
                        rowButton("##follow", followMin, ICON_CAMERA, isSubject, followTip);
                    followColour = followIcon;
                    if (followClicked) {
                        EditorAction action{EditorActionType::SetFollowRecordedPlayer};
                        action.value = true;
                        action.id    = row.key;
                        ctx.submitAction(std::move(action));
                    }
                    auto const [moveClicked, moveIcon] = rowButton("##teleport", moveMin, ICON_MOVE, false, moveTip);
                    moveColour                         = moveIcon;
                    if (moveClicked) {
                        EditorAction action{EditorActionType::TeleportToEntity};
                        action.id = row.key;
                        ctx.submitAction(std::move(action));
                    }
                }
                ImU32 const       marker   = row.kind == WorldEntityKind::Player ? theme::kAccent
                                           : row.kind == WorldEntityKind::Mob    ? theme::kSuccess
                                                                                 : theme::kTextDim;
                char const* const kindIcon = row.kind == WorldEntityKind::Player ? ICON_USER
                                           : row.kind == WorldEntityKind::Mob    ? ICON_ENTITY_MOB
                                                                                 : ICON_ENTITY_OTHER;
                float const       iconBox  = 16.0f * scale;
                widgets::drawIconCentred(
                    drawList,
                    kindIcon,
                    {min.x, min.y + std::floor((rowH - iconBox) * 0.5f)},
                    iconBox,
                    dim ? theme::withAlpha(marker, 0x66) : marker
                );

                float const textY = min.y + std::floor((rowH - ImGui::GetFontSize()) * 0.5f);
                float       textX = min.x + 19.0f * scale;
                // The name keeps its first few characters; the tags give way first, as when the row buttons show.
                std::array<std::string const*, 2> tags{};
                std::array<float, 2>              tagWidths{};
                size_t                            tagCount = 0;
                if (row.recorder) tags[tagCount++] = &recorder;
                if (!row.present) tags[tagCount++] = &absent;
                for (size_t t = 0; t < tagCount; ++t) {
                    tagWidths[t] = ImGui::CalcTextSize(tags[t]->c_str()).x + 6.0f * scale;
                }
                float const  fullW     = ImGui::CalcTextSize(row.label.c_str()).x;
                size_t const tagsShown = entity_menu::rowTagsShown(
                    std::max(0.0f, textRight - textX - 6.0f * scale),
                    fullW,
                    minNameW,
                    std::span<float const>(tagWidths.data(), tagCount)
                );
                float tagsWidth = 0.0f;
                for (size_t t = 0; t < tagsShown; ++t) tagsWidth += tagWidths[t];
                float const nameBudget = entity_menu::rowLabelWidth(textX, textRight, tagsWidth + 6.0f * scale);
                auto const  parts      = entity_menu::splitRowLabel(row.label);
                std::string label;
                if (fullW <= nameBudget || parts.suffix.empty()) {
                    label = ellipsizeEnd(row.label, nameBudget);
                } else {
                    // A shortened entity name keeps its number: "wandering_tr… #8801".
                    std::string const suffix(parts.suffix);
                    float const       suffixW = ImGui::CalcTextSize(suffix.c_str()).x;
                    label = ellipsizeEnd(std::string(parts.name), std::max(0.0f, nameBudget - suffixW)) + suffix;
                }
                float const      labelW = ImGui::CalcTextSize(label.c_str()).x;
                std::string_view idText = entity_menu::entityRawId(row.key);
                if (row.kind == WorldEntityKind::Player)
                    idText = row.uuid.empty() ? std::string_view(row.key) : row.uuid;
                if (!idText.empty() && !eyeHovered && ImGui::IsWindowHovered()
                    && ImGui::IsMouseHoveringRect({textX, min.y}, {textX + labelW, max.y})) {
                    std::string const idTip = "playback.refactorEditor.world.entityIdTip"_tr(idText);
                    drawSideTooltip(idTip.c_str(), {textX, min.y}, {textX + labelW, max.y});
                }
                drawList->PushClipRect(min, {textRight, max.y}, true);
                drawList->AddText({textX, textY}, dim ? theme::kTextDim : theme::kText, label.c_str());
                textX += labelW + 6.0f * scale;
                for (size_t t = 0; t < tagsShown; ++t) {
                    drawList->AddText(
                        {textX, textY},
                        dim ? theme::withAlpha(theme::kTextDim, 0x80) : theme::kTextDim,
                        tags[t]->c_str()
                    );
                    textX += tagWidths[t];
                }
                drawList->PopClipRect();
                if (followColour) widgets::drawIconCentred(drawList, ICON_CAMERA, followMin, rowH, *followColour);
                if (moveColour) widgets::drawIconCentred(drawList, ICON_MOVE, moveMin, rowH, *moveColour);
                drawEyeToggle(eyeMin, rowH, dim, eyeHovered && !filteredOut, filteredOut);

                ImGui::SetCursorScreenPos(min);
                ImGui::Dummy({width, rowH});
                ImGui::PopID();
            }
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();
    }

    // Always shown, with a count of 0 too, so hiding the first row does not push the cards below down.
    {
        std::string const footer = "playback.refactorEditor.world.hiddenFooter"_tr(visibility.hiddenEntities.size());
        std::string_view constexpr separator = " \xc2\xb7 ";
        size_t const split                   = footer.find(separator);
        if (split == std::string::npos || ImGui::CalcTextSize(footer.c_str()).x <= ImGui::GetContentRegionAvail().x) {
            drawWrappedHint(footer);
        } else {
            drawWrappedHint(footer.substr(0, split));
            drawWrappedHint(footer.substr(split + separator.size()));
        }
    }
    endCollapsibleCard();
}

void DetailsPanel::drawWorldRenderFilterCard(EditorFrameContext const& ctx) {
    using Visibility = state::editing::model::SceneVisibility;
    struct Pill {
        bool Visibility::* flag;
        std::string        label;
        bool               supported{true};
    };
    bool const       supportsHideParticles = ports::platformHost().traits().supportsHideParticles;
    std::array const pills{
        Pill{&Visibility::hidePlayers, "playback.refactorEditor.world.filter.players"_tr()},
        Pill{&Visibility::hideSpectators, "playback.refactorEditor.world.filter.spectators"_tr()},
        Pill{&Visibility::hideHostileMobs, "playback.refactorEditor.world.filter.hostileMobs"_tr()},
        Pill{&Visibility::hidePassiveMobs, "playback.refactorEditor.world.filter.passiveMobs"_tr()},
        Pill{&Visibility::hideItemDrops, "playback.refactorEditor.world.filter.itemDrops"_tr()},
        Pill{&Visibility::hideXpOrbs, "playback.refactorEditor.world.filter.xpOrbs"_tr()},
        Pill{&Visibility::hideProjectiles, "playback.refactorEditor.world.filter.projectiles"_tr()},
        Pill{&Visibility::hideOtherEntities, "playback.refactorEditor.world.filter.otherEntities"_tr()},
        Pill{&Visibility::hideParticles, "playback.refactorEditor.world.filter.particles"_tr(), supportsHideParticles},
    };
    auto const& visibility = ctx.state.project->visibility;
    auto const  isShown    = [&](Pill const& pill) { return !pill.supported || !(visibility.*pill.flag); };
    auto const  shown      = std::ranges::count_if(pills, isShown);

    std::string const         title = "playback.refactorEditor.world.renderFilter"_tr();
    CollapsibleCardSpec const spec{
        "##card-world-render-filter",
        title.c_str(),
        std::to_string(shown) + "/" + std::to_string(pills.size())
    };
    if (!beginCollapsibleCard(spec, mWorldRenderFilterOpen)) return;

    float const scale  = metrics::scale();
    float const gap    = 4.0f * scale;
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float       textW  = 0.0f;
    for (auto const& pill : pills) textW = std::max(textW, ImGui::CalcTextSize(pill.label.c_str()).x);
    // Each chip is an eye and a left-aligned label. These are independent toggles, so an on chip stays neutral.
    float const padX    = 8.0f * scale;
    float const iconW   = ImGui::GetFontSize();
    float const iconGap = 6.0f * scale;
    float const needW   = padX + iconW + iconGap + textW + padX;
    auto const  cellFor = [&](int cols) {
        return std::floor((availW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
    };
    int const   cols  = cellFor(3) >= needW ? 3 : (cellFor(2) >= needW ? 2 : 1);
    float const cellW = cellFor(cols);
    float const chipH = ImGui::GetFrameHeight();
    ImDrawList* dl    = ImGui::GetWindowDrawList();
    float const round = theme::kButtonRounding * scale;
    for (size_t i = 0; i < pills.size(); ++i) {
        if (i % static_cast<size_t>(cols) != 0) ImGui::SameLine(0.0f, gap);
        auto const& pill = pills[i];
        bool const  on   = isShown(pill);
        ImGui::PushID(static_cast<int>(i));
        ImGui::BeginDisabled(!pill.supported);
        bool const   clicked = ImGui::InvisibleButton("##world-filter", {cellW, chipH});
        bool const   hovered = ImGui::IsItemHovered();
        ImVec2 const min     = ImGui::GetItemRectMin();
        ImVec2 const max     = ImGui::GetItemRectMax();
        ImU32 const  fill    = hovered ? theme::kButtonHover : theme::kButtonSubtle;
        dl->AddRectFilled(min, max, ImGui::GetColorU32(on ? fill : theme::withAlpha(fill, 0x80)), round);
        dl->AddRect(min, max, ImGui::GetColorU32(theme::kButtonSubtleBorder), round);
        widgets::drawIconCentred(
            dl,
            on ? ICON_EYE : ICON_HIDE,
            {min.x + padX, min.y + std::floor((chipH - iconW) * 0.5f)},
            iconW,
            ImGui::GetColorU32(on ? theme::kIconActive : theme::kTextDim)
        );
        float const textX = min.x + padX + iconW + iconGap;
        dl->PushClipRect({textX, min.y}, {max.x - padX * 0.5f, max.y}, true);
        dl->AddText(
            {textX, min.y + std::floor((chipH - ImGui::GetFontSize()) * 0.5f)},
            ImGui::GetColorU32(on ? theme::kText : theme::kTextDim),
            pill.label.c_str()
        );
        dl->PopClipRect();
        ImGui::EndDisabled();
        if (pill.supported && clicked) {
            Visibility next = visibility;
            next.*pill.flag = on;
            EditorAction action{EditorActionType::SetVisibilityFilter};
            action.visibility = std::move(next);
            ctx.submitAction(std::move(action));
        }
        ImGui::PopID();
    }
    endCollapsibleCard();
}

void DetailsPanel::drawWorldHudCard(EditorFrameContext const& ctx) {
    static constexpr std::array kElements{
        visuals::HudElement::Chat,
        visuals::HudElement::BossBar,
        visuals::HudElement::Title,
        visuals::HudElement::Scoreboard,
        visuals::HudElement::ActionBar,
        visuals::HudElement::Hotbar,
        visuals::HudElement::PlayerNameTags,
        visuals::HudElement::MobNameTags,
    };
    auto const                shownCount = std::ranges::count_if(kElements, [&](visuals::HudElement element) {
        return ctx.ui.isHudElementShown(element);
    });
    std::string const         title      = "playback.refactorEditor.world.hudNameTags"_tr();
    CollapsibleCardSpec const spec{
        "##card-world-hud",
        title.c_str(),
        "playback.refactorEditor.world.shownCount"_tr(shownCount, kElements.size())
    };
    if (!beginCollapsibleCard(spec, mWorldHudOpen)) return;

    ImGui::TextDisabled("%s", "playback.refactorEditor.inspector.hud"_tr().c_str());
    {
        struct Toggle {
            visuals::HudElement element;
            std::string         label;
        };
        std::array const toggles{
            Toggle{visuals::HudElement::Chat,       "playback.refactorEditor.inspector.hudChat"_tr()      },
            Toggle{visuals::HudElement::BossBar,    "playback.refactorEditor.inspector.hudBossBar"_tr()   },
            Toggle{visuals::HudElement::Title,      "playback.refactorEditor.inspector.hudTitle"_tr()     },
            Toggle{visuals::HudElement::Scoreboard, "playback.refactorEditor.inspector.hudScoreboard"_tr()},
            Toggle{visuals::HudElement::ActionBar,  "playback.refactorEditor.inspector.hudActionBar"_tr() },
            Toggle{visuals::HudElement::Hotbar,     "playback.refactorEditor.inspector.hudHotbar"_tr()    },
        };
        float const scale = metrics::scale();
        int const   cols  = ImGui::GetContentRegionAvail().x >= 180.0f * scale ? 2 : 1;
        if (cols == 2) {
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 2.0f * scale});
            if (ImGui::BeginTable("##hud-grid", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
                for (auto const& toggle : toggles) {
                    ImGui::TableNextColumn();
                    bool shown = ctx.ui.isHudElementShown(toggle.element);
                    ImGui::PushID(static_cast<int>(toggle.element));
                    if (ImGui::Checkbox((toggle.label + "##set-hud").c_str(), &shown))
                        ctx.dispatch(state::editor::actions::SetHudElementShown{toggle.element, shown});
                    ImGui::PopID();
                    if (toggle.element == visuals::HudElement::Hotbar)
                        widgets::itemTooltip("playback.refactorEditor.inspector.hudHotbarHint"_tr().c_str());
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        } else {
            for (auto const& toggle : toggles) {
                bool shown = ctx.ui.isHudElementShown(toggle.element);
                ImGui::PushID(static_cast<int>(toggle.element));
                if (ImGui::Checkbox((toggle.label + "##set-hud").c_str(), &shown))
                    ctx.dispatch(state::editor::actions::SetHudElementShown{toggle.element, shown});
                ImGui::PopID();
                if (toggle.element == visuals::HudElement::Hotbar)
                    widgets::itemTooltip("playback.refactorEditor.inspector.hudHotbarHint"_tr().c_str());
            }
        }
        drawWrappedHint("playback.refactorEditor.inspector.hudHint"_tr());
    }

    property::separator();
    ImGui::TextDisabled("%s", "playback.refactorEditor.inspector.nameTags"_tr().c_str());
    {
        struct Toggle {
            visuals::HudElement element;
            std::string         label;
        };
        std::array const toggles{
            Toggle{visuals::HudElement::PlayerNameTags, "playback.refactorEditor.inspector.nameTagsPlayers"_tr()},
            Toggle{visuals::HudElement::MobNameTags,    "playback.refactorEditor.inspector.nameTagsMobs"_tr()   },
        };
        float const scale = metrics::scale();
        int const   cols  = ImGui::GetContentRegionAvail().x >= 180.0f * scale ? 2 : 1;
        if (cols == 2) {
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 2.0f * scale});
            if (ImGui::BeginTable(
                    "##nametags-grid",
                    2,
                    ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX
                )) {
                for (auto const& toggle : toggles) {
                    ImGui::TableNextColumn();
                    bool shown = ctx.ui.isHudElementShown(toggle.element);
                    ImGui::PushID(static_cast<int>(toggle.element));
                    if (ImGui::Checkbox((toggle.label + "##set-nametag").c_str(), &shown))
                        ctx.dispatch(state::editor::actions::SetHudElementShown{toggle.element, shown});
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        } else {
            for (auto const& toggle : toggles) {
                bool shown = ctx.ui.isHudElementShown(toggle.element);
                ImGui::PushID(static_cast<int>(toggle.element));
                if (ImGui::Checkbox((toggle.label + "##set-nametag").c_str(), &shown))
                    ctx.dispatch(state::editor::actions::SetHudElementShown{toggle.element, shown});
                ImGui::PopID();
            }
        }
        drawWrappedHint("playback.refactorEditor.inspector.nameTagsHint"_tr());
    }
    endCollapsibleCard();
}

void DetailsPanel::drawWorldEnvironmentCard(EditorFrameContext const& ctx) {
    std::string const title = "playback.refactorEditor.world.environment"_tr();
    if (!beginCollapsibleCard({"##card-world-env", title.c_str()}, mWorldEnvironmentOpen)) {
        mDaytimeOverrideDragging = false;
        return;
    }
    {
        auto const  project = ctx.state.project;
        float const scale   = metrics::scale();

        // Wide cards put the group labels in a column left of the controls; narrow ones put them above.
        std::string const timeLabel    = "playback.refactorEditor.worldEnv.timeLabel"_tr();
        std::string const weatherLabel = "playback.refactorEditor.worldEnv.weatherLabel"_tr();
        std::string const skyLabel     = "playback.refactorEditor.worldEnv.skyLabel"_tr();
        float const       widestLabel  = std::max(
            {ImGui::CalcTextSize(timeLabel.c_str()).x,
                    ImGui::CalcTextSize(weatherLabel.c_str()).x,
                    ImGui::CalcTextSize(skyLabel.c_str()).x}
        );
        auto const columns = export_layout::rowLayout(
            std::max(1.0f, ImGui::GetContentRegionAvail().x),
            widestLabel,
            36.0f * scale,
            220.0f * scale,
            12.0f * scale
        );
        bool       firstGroup = true;
        auto const beginGroup = [&](std::string const& label) {
            if (!firstGroup) ImGui::Dummy({0.0f, 6.0f * scale});
            firstGroup = false;
            if (columns.stacked) {
                ImGui::TextDisabled("%s", label.c_str());
                return;
            }
            ImVec2 const pos = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddText(
                {pos.x, std::round(pos.y + (ImGui::GetFrameHeight() - ImGui::GetFontSize()) * 0.5f)},
                theme::kTextDim,
                label.c_str()
            );
            ImGui::Indent(columns.labelWidth);
        };
        auto const endGroup = [&] {
            if (!columns.stacked) ImGui::Unindent(columns.labelWidth);
        };
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);

        beginGroup(timeLabel);
        bool const daytimeEnabled = project->daytimeOverrideEnabled;
        if (property::switchRow(
                "##world-daytime-override",
                "playback.refactorEditor.worldEnv.daytimeOverride"_tr(),
                daytimeEnabled
            )) {
            EditorAction action{EditorActionType::SetDaytimeOverride};
            action.value = !daytimeEnabled;
            action.tick  = state::editing::model::clampTimeOfDayTicks(project->daytimeOverrideTicks);
            ctx.submitAction(std::move(action));
        }
        if (!daytimeEnabled) mDaytimeOverrideDragging = false;
        {
            std::string const offReason = "playback.refactorEditor.worldEnv.whyDaytimeOff"_tr();
            int const         displayedDaytime =
                mDaytimeOverrideDragging ? mDaytimeOverrideDragValue : project->daytimeOverrideTicks;
            auto const submitDaytime = [&](int nextTicks) {
                int const clamped = state::editing::model::clampTimeOfDayTicks(nextTicks);
                if (daytimeEnabled && clamped != project->daytimeOverrideTicks) {
                    EditorAction action{EditorActionType::SetDaytimeOverride};
                    action.value = true;
                    action.tick  = clamped;
                    ctx.submitAction(std::move(action));
                }
            };
            ImGui::BeginDisabled(!daytimeEnabled);
            int               daytimeInput = displayedDaytime;
            std::string const clock        = formatMinecraftClock(displayedDaytime);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderInt(
                    "##world-daytime-ticks",
                    &daytimeInput,
                    state::editing::model::MinTimeOfDayTicks,
                    state::editing::model::DayCycleTicks,
                    clock.c_str(),
                    ImGuiSliderFlags_NoInput
                )) {
                if (ImGui::IsItemActive()) {
                    mDaytimeOverrideDragging  = true;
                    mDaytimeOverrideDragValue = state::editing::model::clampTimeOfDayTicks(daytimeInput);
                }
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                mDaytimeOverrideDragging = false;
                submitDaytime(daytimeInput);
            } else if (!ImGui::IsItemActive() && mDaytimeOverrideDragging) {
                mDaytimeOverrideDragging = false;
            }
            drawDisabledItemTip(!daytimeEnabled, offReason);
            ImGui::BeginGroup();
            drawTimeOfDayPresetChips("world-daytime-presets", displayedDaytime, submitDaytime, theme::kAccent);
            ImGui::EndGroup();
            drawDisabledItemTip(!daytimeEnabled, offReason);
            ImGui::EndDisabled();
        }
        if (keyframe::hasActiveTimeOfDayTrack(*project)) {
            drawWrappedHint("playback.refactorEditor.worldEnv.daytimeTrackActiveHint"_tr());
        }
        endGroup();

        beginGroup(weatherLabel);
        {
            using Mode = state::editing::model::WeatherOverride;
            static constexpr std::array kModes{
                Mode::Recorded,
                Mode::Clear,
                Mode::Overcast,
                Mode::Rain,
                Mode::Snow,
                Mode::Thunder,
            };
            auto const submitWeather = [&](Mode mode) {
                if (project->weatherOverride != mode) {
                    EditorAction action{EditorActionType::SetWeatherOverride};
                    action.kind = static_cast<int>(mode);
                    ctx.submitAction(std::move(action));
                }
            };
            std::vector<std::string> labels;
            std::vector<float>       textWidths;
            int                      selected = -1;
            for (size_t i = 0; i < kModes.size(); ++i) {
                labels.push_back(weatherModeLabel(kModes[i]));
                textWidths.push_back(ImGui::CalcTextSize(labels.back().c_str()).x);
                if (project->weatherOverride == kModes[i]) selected = static_cast<int>(i);
            }
            auto const layout = entity_menu::segmentRowOrGrid(
                textWidths,
                12.0f * scale,
                2.0f * scale,
                std::max(1.0f, ImGui::GetContentRegionAvail().x),
                200.0f * scale
            );
            if (!layout.widths.empty()) {
                int const clicked = drawSegmentButtons("world-weather-mode", labels, layout.widths, selected);
                if (clicked >= 0) submitWeather(kModes[static_cast<size_t>(clicked)]);
            } else {
                drawWeatherModeChips(
                    "world-weather-mode",
                    project->weatherOverride,
                    submitWeather,
                    theme::kAccent,
                    layout.gridColumns
                );
            }
        }
        if (keyframe::hasActiveWeatherTrack(*project)) {
            drawWrappedHint("playback.refactorEditor.worldEnv.weatherTrackActiveHint"_tr());
        }
        endGroup();

        beginGroup(skyLabel);
        using state::editing::model::SkyMode;
        bool const rendererSupported = visuals::isReplaySolidSkyRendererSupported();
        bool const solid             = project->skyMode == SkyMode::Solid;
        auto const submitSky         = [&](SkyMode mode, int color) {
            if (project->skyMode != mode || project->skyColor != color) {
                EditorAction action{EditorActionType::SetSkyOverride};
                action.kind = static_cast<int>(mode);
                action.tick = color;
                ctx.submitAction(std::move(action));
            }
        };
        std::string const rendererReason = "playback.refactorEditor.worldEnv.skyRendererUnsupported"_tr();
        {
            std::array const labels{
                "playback.refactorEditor.worldEnv.skyVanilla"_tr(),
                "playback.refactorEditor.worldEnv.skySolid"_tr(),
            };
            float const segmentPad = 10.0f * scale;
            std::array  widths{
                std::round(ImGui::CalcTextSize(labels[0].c_str()).x + segmentPad * 2.0f),
                std::round(ImGui::CalcTextSize(labels[1].c_str()).x + segmentPad * 2.0f),
            };
            // An already selected solid sky stays clickable under an unsupported renderer so it can be left.
            std::array<bool, 2> const        disabled{false, !rendererSupported && !solid};
            std::array<char const*, 2> const tips{nullptr, rendererSupported ? nullptr : rendererReason.c_str()};
            int const clicked = drawSegmentButtons("world-sky-mode", labels, widths, solid ? 1 : 0, disabled, tips);
            if (clicked == 0) submitSky(SkyMode::Vanilla, project->skyColor);
            if (clicked == 1) submitSky(SkyMode::Solid, project->skyColor);
        }
        {
            struct SkyPreset {
                int         color;
                char const* key;
            };
            static constexpr std::array kSkyPresets{
                SkyPreset{0x00FF00, "playback.refactorEditor.worldEnv.skyGreen"  },
                SkyPreset{0x0000FF, "playback.refactorEditor.worldEnv.skyBlue"   },
                SkyPreset{0xFF00FF, "playback.refactorEditor.worldEnv.skyMagenta"},
                SkyPreset{0x000000, "playback.refactorEditor.worldEnv.skyBlack"  },
                SkyPreset{0xFFFFFF, "playback.refactorEditor.worldEnv.skyWhite"  },
            };
            auto const toVec4 = [](int rgb) {
                return ImVec4(
                    static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
                    static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
                    static_cast<float>(rgb & 0xFF) / 255.0f,
                    1.0f
                );
            };
            bool const        swatchesOff = !solid || !rendererSupported;
            std::string const offTip = !solid ? "playback.refactorEditor.worldEnv.whySkyVanilla"_tr() : rendererReason;
            bool const        customSelected = std::ranges::none_of(kSkyPresets, [&](SkyPreset const& preset) {
                return preset.color == project->skyColor;
            });

            // Swatches line up in columns as wide as their widest caption, each caption centred under its swatch; the
            // cells wrap onto more lines when the row is narrow.
            constexpr size_t         kCells = kSkyPresets.size() + 1;
            std::vector<std::string> captions;
            std::vector<float>       cellWidths;
            float const              swatch = ImGui::GetFrameHeight();
            for (size_t i = 0; i < kCells; ++i) {
                captions.push_back(
                    i < kSkyPresets.size() ? playback::i18n::lookup(kSkyPresets[i].key)
                                           : "playback.refactorEditor.worldEnv.skyCustom"_tr()
                );
                cellWidths.push_back(std::max(swatch, ImGui::CalcTextSize(captions.back().c_str()).x));
            }
            float const availRow = ImGui::GetContentRegionAvail().x;
            float       sumW     = 0.0f;
            for (float const w : cellWidths) sumW += w;
            // One row with a tighter gap when that fits; otherwise lines of even length, so no swatch is left alone.
            float const         gapRoom = (availRow - sumW) / static_cast<float>(kCells - 1);
            float const         cellGap = std::clamp(gapRoom, 3.0f * scale, 8.0f * scale);
            float const         lineH   = swatch + 2.0f * scale + ImGui::GetFontSize();
            auto const          lines   = entity_menu::balancedFlowLines(cellWidths, cellGap, availRow);
            std::vector<size_t> column(kCells);
            std::vector<float>  columnW;
            for (size_t i = 0; i < kCells; ++i) {
                column[i] = (i == 0 || lines[i] != lines[i - 1]) ? 0 : column[i - 1] + 1;
                if (columnW.size() <= column[i]) columnW.push_back(0.0f);
                columnW[column[i]] = std::max(columnW[column[i]], cellWidths[i]);
            }
            ImVec2 const origin = ImGui::GetCursorScreenPos();
            ImDrawList*  dl     = ImGui::GetWindowDrawList();
            float        x      = origin.x;
            int          line   = 0;
            ImGui::Dummy({0.0f, 2.0f * scale});
            ImVec2 const top{origin.x, ImGui::GetCursorScreenPos().y};
            ImGui::BeginDisabled(swatchesOff);
            for (size_t i = 0; i < kCells; ++i) {
                if (lines[i] != line) {
                    line = lines[i];
                    x    = origin.x;
                }
                float const cellW = columnW[column[i]];
                x                 = origin.x;
                for (size_t c = 0; c < column[i]; ++c) x += columnW[c] + cellGap;
                float const  y = top.y + static_cast<float>(line) * (lineH + 4.0f * scale);
                ImVec2 const swatchMin{std::round(x + (cellW - swatch) * 0.5f), y};
                ImGui::SetCursorScreenPos(swatchMin);
                ImGui::PushID(static_cast<int>(i));
                bool selectedCell = false;
                if (i < kSkyPresets.size()) {
                    auto const& preset = kSkyPresets[i];
                    if (ImGui::ColorButton(
                            "##world-sky-preset",
                            toVec4(preset.color),
                            ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha,
                            ImVec2(swatch, swatch)
                        )) {
                        submitSky(SkyMode::Solid, preset.color);
                    }
                    selectedCell = solid && project->skyColor == preset.color;
                } else {
                    ImVec4 custom = toVec4(project->skyColor);
                    float  rgb[3]{custom.x, custom.y, custom.z};
                    if (ImGui::ColorEdit3(
                            "##world-sky-custom",
                            rgb,
                            ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoTooltip
                                | ImGuiColorEditFlags_DisplayHex
                        )) {
                        auto const channel = [](float v) {
                            return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                        };
                        submitSky(SkyMode::Solid, (channel(rgb[0]) << 16) | (channel(rgb[1]) << 8) | channel(rgb[2]));
                    }
                    selectedCell = solid && customSelected;
                    if (!selectedCell) {
                        ImVec2 const min      = ImGui::GetItemRectMin();
                        ImVec2 const max      = ImGui::GetItemRectMax();
                        float const  rounding = theme::kFrameRounding * scale;
                        if (swatchesOff) {
                            dl->AddRectFilled(min, max, ImGui::GetColorU32(theme::kButtonDisabled), rounding);
                            dl->AddRect(
                                min,
                                max,
                                ImGui::GetColorU32(theme::kButtonDisabledBorder),
                                rounding,
                                0,
                                1.0f * scale
                            );
                            widgets::drawIconCentred(
                                dl,
                                ICON_ADD,
                                min,
                                swatch,
                                ImGui::GetColorU32(theme::kButtonDisabledText)
                            );
                        } else {
                            dl->AddRectFilled(min, max, ImGui::GetColorU32(theme::kInspectorCard), rounding);
                            dl->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_Button), rounding);
                            dl->AddRect(min, max, ImGui::GetColorU32(ImGuiCol_Border), rounding, 0, 1.0f * scale);
                            widgets::drawIconCentred(dl, ICON_ADD, min, swatch, ImGui::GetColorU32(theme::kText));
                        }
                    }
                }
                drawDisabledItemTip(swatchesOff, offTip);
                if (selectedCell) {
                    float const ring = 2.0f * scale;
                    dl->AddRect(
                        {ImGui::GetItemRectMin().x - ring, ImGui::GetItemRectMin().y - ring},
                        {ImGui::GetItemRectMax().x + ring, ImGui::GetItemRectMax().y + ring},
                        ImGui::GetColorU32(theme::kText),
                        3.0f * scale,
                        0,
                        1.5f * scale
                    );
                }
                ImGui::PopID();
                float const captionW = ImGui::CalcTextSize(captions[i].c_str()).x;
                dl->AddText(
                    {std::round(x + (cellW - captionW) * 0.5f), y + swatch + 2.0f * scale},
                    ImGui::GetColorU32(swatchesOff ? theme::kButtonDisabledText : theme::kTextDim),
                    captions[i].c_str()
                );
                x += cellW + cellGap;
            }
            ImGui::EndDisabled();
            ImGui::SetCursorScreenPos(top);
            ImGui::Dummy({1.0f, static_cast<float>(line + 1) * lineH + static_cast<float>(line) * 4.0f * scale});
        }
        if (solid) {
            auto const status = visuals::getReplaySkyStatus();
            if (!rendererSupported) {
                drawWrappedHint(rendererReason);
            } else if (status.reason == visuals::ReplaySkyInactiveReason::UnderLiquid) {
                drawWrappedHint("playback.refactorEditor.worldEnv.skyInactiveLiquid"_tr());
            } else if (status.reason == visuals::ReplaySkyInactiveReason::Dimension) {
                drawWrappedHint("playback.refactorEditor.worldEnv.skyInactiveDimension"_tr());
            }
        }
        drawWrappedHint("playback.refactorEditor.worldEnv.skyHint"_tr());
        endGroup();
        ImGui::PopStyleVar();
    }
    endCollapsibleCard();
}

} // namespace playback::editor::ui
