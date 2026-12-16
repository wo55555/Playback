#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"

#include "playback/audio/ExternalAudioCache.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace details_detail;

namespace {

[[nodiscard]] std::filesystem::path utf8ToPath(std::string const& value) {
    auto const* begin = reinterpret_cast<char8_t const*>(value.data());
    return std::filesystem::path(std::u8string{begin, begin + value.size()});
}

template <typename SubmitVolumeFn>
void drawAudioVolumeControl(
    char const*        idPrefix,
    bool               editable,
    bool               antiDriftTouch,
    float              committedVolume,
    std::string const& targetId,
    std::string&       dragId,
    bool&              dragging,
    float&             dragValue,
    SubmitVolumeFn&&   onCommit
) {
    if (dragging && dragId != targetId) {
        dragging = false;
        dragId.clear();
    }
    float const committed = state::editing::model::clampAudioVolume(committedVolume);
    float const displayed = (dragging && dragId == targetId) ? dragValue : committed;
    float       volumePct = displayed * 100.0f;

    std::string const sliderId      = std::string("##") + idPrefix + "-volume";
    bool              volumeEnded   = false;
    bool const        volumeChanged = property::numericSliderRow(
        sliderId.c_str(),
        "playback.refactorEditor.audio.volume"_tr().c_str(),
        &volumePct,
        0.0f,
        200.0f,
        5.0f,
        "%.0f%%",
        100.0f,
        antiDriftTouch,
        &volumeEnded
    );
    if (editable) {
        if (volumeChanged && !volumeEnded) {
            dragging  = true;
            dragId    = targetId;
            dragValue = state::editing::model::clampAudioVolume(volumePct / 100.0f);
        }
        if (volumeEnded) {
            float const finalVolume = state::editing::model::clampAudioVolume(volumePct / 100.0f);
            dragging                = false;
            dragId.clear();
            if (std::abs(finalVolume - committed) > 1e-4f) {
                onCommit(finalVolume);
            }
        } else if (!volumeChanged && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && dragging && dragId == targetId) {
            dragging = false;
            dragId.clear();
        }
    } else if (dragging) {
        dragging = false;
        dragId.clear();
    }

    static constexpr float kVolumePresets[] = {0.5f, 1.0f, 1.5f};
    ImGui::PushID(idPrefix);
    drawPresetChips<float>(
        kVolumePresets,
        [](float preset) {
            char buf[16]{};
            std::snprintf(buf, sizeof(buf), "%.0f%%", static_cast<double>(preset * 100.0f));
            return std::string(buf);
        },
        [displayed](float preset) { return std::abs(displayed - preset) < 0.005f; },
        [](float) { return theme::kAccent; },
        [&](float preset) {
            dragging = false;
            dragId.clear();
            if (std::abs(preset - committed) > 1e-4f) {
                onCommit(preset);
            }
        }
    );
    ImGui::PopID();
}

} // namespace

bool DetailsPanel::drawAudioTrack(EditorFrameContext const& ctx) {
    auto const selectedTrackId = ctx.selection.selectedAudioTrackId();
    if (!selectedTrackId) {
        mAudioTrackNameId.clear();
        mAudioTrackNameBuffer.fill('\0');
        mAudioTrackNameEditing = false;
        mAudioTrackVolumeDragId.clear();
        mAudioTrackVolumeDragging  = false;
        mAudioTrackVolumeDragValue = 1.0f;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const* track   = state::editing::ClipOps::findAudioTrack(*project, *selectedTrackId);
    if (!track) {
        mAudioTrackNameId.clear();
        mAudioTrackNameBuffer.fill('\0');
        mAudioTrackNameEditing = false;
        mAudioTrackVolumeDragId.clear();
        mAudioTrackVolumeDragging  = false;
        mAudioTrackVolumeDragValue = 1.0f;
        property::beginInspector(
            "playback.refactorEditor.audio.trackDetailsTitle"_tr(),
            "playback.refactorEditor.details.noSelection"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.noSelection"_tr().c_str());
        return true;
    }

    bool const editable = !track->locked;
    if (!editable) {
        mAudioTrackNameEditing = false;
        mAudioTrackVolumeDragId.clear();
        mAudioTrackVolumeDragging = false;
    }

    std::string const title =
        track->name.empty() ? "playback.refactorEditor.audio.trackDetailsTitle"_tr() : track->name;
    std::string const subtitle =
        "playback.refactorEditor.audio.clipCount"_tr() + ": " + std::to_string(track->clips.size());
    std::string const                badgeText = track->locked
                                                   ? "playback.refactorEditor.details.locked"_tr()
                                                   : (track->muted ? "playback.refactorEditor.audio.muted"_tr() : std::string{});
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = badgeText;
    headerOpts.badgeColor      = track->locked ? theme::kWarning : theme::kAudioAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        drawTrackHeaderToggles(
            "audio",
            track->enabled,
            track->locked,
            [&](bool nextEnabled) {
                if (track->locked) return;
                EditorAction action{EditorActionType::SetAudioTrackEnabled};
                action.id    = track->id;
                action.value = nextEnabled;
                ctx.submitAction(std::move(action));
            },
            [&](bool nextLocked) {
                EditorAction action{EditorActionType::SetAudioTrackLocked};
                action.id    = track->id;
                action.value = nextLocked;
                ctx.submitAction(std::move(action));
            },
            !track->locked
        );
    };
    property::beginInspector(title, subtitle, headerOpts);

    if (property::beginCard("##card-audio-track", "playback.refactorEditor.details.cardTrackSettings"_tr().c_str())) {
        drawWrappedHint("playback.refactorEditor.audio.trackHint"_tr());
        property::separator();

        if (mAudioTrackNameId != track->id || !mAudioTrackNameEditing) {
            mAudioTrackNameId     = track->id;
            mAudioTrackNameBuffer = {};
            track->name.copy(mAudioTrackNameBuffer.data(), mAudioTrackNameBuffer.size() - 1);
        }

        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.nameLabel"_tr(),
            "playback.refactorEditor.audio.clipCount"_tr(),
        });

        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##audio-track-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.nameLabel"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!editable);
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputText("##audio-track-name", mAudioTrackNameBuffer.data(), mAudioTrackNameBuffer.size());
            mAudioTrackNameEditing = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                std::string name = mAudioTrackNameBuffer.data();
                if (!name.empty() && name != track->name) {
                    EditorAction action{EditorActionType::RenameAudioTrack};
                    action.id   = track->id;
                    action.name = std::move(name);
                    ctx.submitAction(std::move(action));
                } else {
                    mAudioTrackNameBuffer = {};
                    track->name.copy(mAudioTrackNameBuffer.data(), mAudioTrackNameBuffer.size() - 1);
                }
            } else if (ImGui::IsItemDeactivated()) {
                mAudioTrackNameEditing = false;
            }
            ImGui::EndDisabled();

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.clipCount"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(std::to_string(track->clips.size()).c_str());

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();

        if (track->clips.empty()) {
            drawWrappedHint("playback.refactorEditor.audio.emptyHint"_tr());
        }

        property::separator();
        ImGui::BeginDisabled(!editable);
        drawAudioVolumeControl(
            "audio-track",
            editable,
            ctx.uiMetrics.enableAntiDriftNumeric,
            track->volume,
            track->id,
            mAudioTrackVolumeDragId,
            mAudioTrackVolumeDragging,
            mAudioTrackVolumeDragValue,
            [&](float nextVolume) {
                EditorAction action{EditorActionType::SetAudioTrackVolume};
                action.id     = track->id;
                action.volume = nextVolume;
                ctx.submitAction(std::move(action));
            }
        );

        property::separator();
        bool muted = track->muted;
        if (ImGui::Checkbox("playback.refactorEditor.audio.muted"_tr().c_str(), &muted)) {
            EditorAction action{EditorActionType::SetAudioTrackMuted};
            action.id    = track->id;
            action.value = muted;
            ctx.submitAction(std::move(action));
        }
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mAudioTrackNameEditing    = false;
        mAudioTrackVolumeDragging = false;
        mAudioTrackVolumeDragId.clear();
    }

    int const playheadTick = std::clamp(ctx.state.currentTick, 0, std::max(0, project->totalTicks));
    if (property::beginCard(
            "##card-audio-playhead",
            "playback.refactorEditor.details.cardPlayheadKeyframe"_tr().c_str()
        )) {
        property::textRow("playback.refactorEditor.details.tick"_tr().c_str(), formatTick(playheadTick).c_str());
        bool const canPickFile = ports::platformHost().traits().supportsFilePicker;
        if (property::actionButton(
                "playback.refactorEditor.audio.addAudioFile"_tr().c_str(),
                editable && canPickFile,
                property::ButtonVariant::Primary,
                ICON_AUDIO
            )
            && canPickFile) {
            utils::requestPickAudioFile([pending = mPendingAudioPick,
                                         trackId = track->id,
                                         playheadTick](std::optional<std::filesystem::path> picked) {
                if (!picked) return;
                std::lock_guard lock(pending->mutex);
                pending->result = PendingAudioPick::Result{
                    PendingAudioPick::Kind::AddClip,
                    trackId,
                    {},
                    playheadTick,
                    std::move(*picked),
                };
            });
        }
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.audio.removeTrack"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::RemoveAudioTrack};
        action.id = track->id;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (track->locked) drawLockedHint();
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawAudioClip(EditorFrameContext const& ctx) {
    auto const selected = ctx.selection.selectedAudioClip();
    if (!selected) {
        mAudioClipPathId.clear();
        mAudioClipPathBuffer.fill('\0');
        mAudioClipPathEditing = false;
        mAudioClipVolumeDragId.clear();
        mAudioClipVolumeDragging  = false;
        mAudioClipVolumeDragValue = 1.0f;
        return false;
    }

    auto const  project = ctx.state.project;
    auto const* track   = state::editing::ClipOps::findAudioTrack(*project, selected->trackId);
    auto const* clip    = track ? state::editing::ClipOps::findAudioClip(*track, selected->clipId) : nullptr;
    if (!track || !clip) {
        mAudioClipPathId.clear();
        mAudioClipPathBuffer.fill('\0');
        mAudioClipPathEditing = false;
        mAudioClipVolumeDragId.clear();
        mAudioClipVolumeDragging  = false;
        mAudioClipVolumeDragValue = 1.0f;
        property::beginInspector(
            "playback.refactorEditor.audio.clipDetailsTitle"_tr(),
            "playback.refactorEditor.details.clipMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.clipMissing"_tr().c_str());
        return true;
    }

    bool const editable = !track->locked;
    if (!editable) {
        mAudioClipPathEditing    = false;
        mAudioClipVolumeDragging = false;
        mAudioClipVolumeDragId.clear();
    }

    if (mAudioClipPathId != clip->id || !mAudioClipPathEditing) {
        mAudioClipPathId     = clip->id;
        mAudioClipPathBuffer = {};
        clip->filePath.copy(mAudioClipPathBuffer.data(), mAudioClipPathBuffer.size() - 1);
    }

    auto const submitProps =
        [&](std::string const& filePath, double trimStartSeconds, double durationSeconds, float volume, bool muted) {
            EditorAction action{EditorActionType::SetAudioClipProps};
            action.id               = track->id;
            action.secondaryId      = clip->id;
            action.path             = utf8ToPath(filePath);
            action.trimStartSeconds = state::editing::model::clampAudioSeconds(trimStartSeconds);
            action.durationSeconds  = state::editing::model::clampAudioSeconds(durationSeconds);
            action.volume           = state::editing::model::clampAudioVolume(volume);
            action.muted            = muted;
            ctx.submitAction(std::move(action));
        };

    std::string const title = clip->name.empty() ? "playback.refactorEditor.audio.clipDetailsTitle"_tr() : clip->name;
    std::string const subtitle  = formatTick(clip->startTick) + " (#" + std::to_string(clip->startTick) + ")";
    std::string const badgeText = track->locked
                                    ? "playback.refactorEditor.details.locked"_tr()
                                    : (clip->muted ? "playback.refactorEditor.audio.muted"_tr() : std::string{});
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = badgeText;
    headerOpts.badgeColor      = track->locked ? theme::kWarning : theme::kAudioAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, clip->startTick); };
    property::beginInspector(title, subtitle, headerOpts);

    if (property::beginCard("##card-audio-clip-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.audio.filePath"_tr(),
            "playback.refactorEditor.audio.status"_tr(),
            "playback.refactorEditor.audio.startTick"_tr(),
            "playback.refactorEditor.audio.trimStart"_tr(),
            "playback.refactorEditor.audio.duration"_tr(),
        });

        ImGui::BeginDisabled(!editable);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##audio-clip-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.filePath"_tr().c_str());
            ImGui::TableNextColumn();
            {
                std::string const browseLabel = "playback.refactorEditor.audio.browse"_tr();
                float const       browseW =
                    ImGui::CalcTextSize(browseLabel.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                float const gap    = ImGui::GetStyle().ItemSpacing.x;
                float const inputW = std::max(40.0f * scale, ImGui::GetContentRegionAvail().x - browseW - gap);
                ImGui::SetNextItemWidth(inputW);
                ImGui::InputText("##audio-clip-path", mAudioClipPathBuffer.data(), mAudioClipPathBuffer.size());
                mAudioClipPathEditing = ImGui::IsItemActive();
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    std::string const nextPath = mAudioClipPathBuffer.data();
                    if (!nextPath.empty() && nextPath != clip->filePath) {
                        submitProps(nextPath, clip->trimStartSeconds, clip->durationSeconds, clip->volume, clip->muted);
                    } else {
                        mAudioClipPathBuffer = {};
                        clip->filePath.copy(mAudioClipPathBuffer.data(), mAudioClipPathBuffer.size() - 1);
                    }
                } else if (ImGui::IsItemDeactivated()) {
                    mAudioClipPathEditing = false;
                }
                ImGui::SameLine(0.0f, gap);
                bool const canPickFile = ports::platformHost().traits().supportsFilePicker;
                ImGui::BeginDisabled(!canPickFile);
                bool const browseClicked =
                    ImGui::Button((browseLabel + "##audio-clip-browse").c_str(), {browseW, 0.0f});
                ImGui::EndDisabled();
                if (browseClicked && canPickFile) {
                    utils::requestPickAudioFile(
                        [pending = mPendingAudioPick,
                         trackId = track->id,
                         clipId  = clip->id](std::optional<std::filesystem::path> picked) {
                            if (!picked) return;
                            std::lock_guard lock(pending->mutex);
                            pending->result = PendingAudioPick::Result{
                                PendingAudioPick::Kind::ReplaceClipPath,
                                trackId,
                                clipId,
                                0,
                                std::move(*picked),
                            };
                        },
                        utf8ToPath(clip->filePath)
                    );
                }
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.status"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            if (clip->filePath.empty()) {
                ImGui::TextDisabled("%s", "playback.refactorEditor.audio.statusFailed"_tr().c_str());
            } else {
                auto const asset = audio::external::getOrRequestAudioAsset(clip->filePath);
                if (!asset) {
                    ImGui::TextDisabled("%s", "playback.refactorEditor.audio.statusLoading"_tr().c_str());
                } else if (asset->state == audio::external::AudioLoadState::Pending) {
                    ImGui::TextDisabled("%s", "playback.refactorEditor.audio.statusLoading"_tr().c_str());
                } else if (asset->state == audio::external::AudioLoadState::Ready) {
                    drawNoticeLine(
                        "playback.refactorEditor.audio.statusReady"_tr(asset->durationSeconds),
                        theme::kSuccess
                    );
                } else {
                    std::string const failedText =
                        asset->errorMessage.empty()
                            ? "playback.refactorEditor.audio.statusFailed"_tr()
                            : ("playback.refactorEditor.audio.statusFailed"_tr() + ": " + asset->errorMessage);
                    drawNoticeLine(failedText, theme::kError);
                }
            }

            int startTick = clip->startTick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.startTick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(clip->startTick), [&] {
                ImGui::InputInt("##audio-clip-start-tick", &startTick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    startTick = project->totalTicks > 0 ? std::clamp(startTick, 0, project->totalTicks)
                                                        : std::max(0, startTick);
                    if (startTick != clip->startTick) {
                        EditorAction action{EditorActionType::MoveAudioClip};
                        action.id          = track->id;
                        action.secondaryId = clip->id;
                        action.tick        = startTick;
                        ctx.submitAction(std::move(action));
                    }
                }
            });

            double trimStart = clip->trimStartSeconds;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.trimStart"_tr().c_str());
            widgets::itemTooltip("playback.refactorEditor.audio.trimStartHint"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputDouble("##audio-clip-trim-start", &trimStart, 0.0, 0.0, "%.2f");
            widgets::itemTooltip("playback.refactorEditor.audio.trimStartHint"_tr().c_str());
            if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(trimStart)) {
                double const clamped = state::editing::model::clampAudioSeconds(trimStart);
                if (std::abs(clamped - clip->trimStartSeconds) > 1e-9) {
                    submitProps(clip->filePath, clamped, clip->durationSeconds, clip->volume, clip->muted);
                }
            }

            double duration = clip->durationSeconds;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.audio.duration"_tr().c_str());
            widgets::itemTooltip("playback.refactorEditor.audio.durationHint"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputDouble("##audio-clip-duration", &duration, 0.0, 0.0, "%.2f");
            widgets::itemTooltip("playback.refactorEditor.audio.durationHint"_tr().c_str());
            if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(duration)) {
                double const clamped = state::editing::model::clampAudioSeconds(duration);
                if (std::abs(clamped - clip->durationSeconds) > 1e-9) {
                    submitProps(clip->filePath, clip->trimStartSeconds, clamped, clip->volume, clip->muted);
                }
            }

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mAudioClipPathEditing = false;
    }

    if (property::beginCard(
            "##card-audio-clip-params",
            "playback.refactorEditor.details.cardParameters"_tr().c_str()
        )) {
        ImGui::BeginDisabled(!editable);
        drawAudioVolumeControl(
            "audio-clip",
            editable,
            ctx.uiMetrics.enableAntiDriftNumeric,
            clip->volume,
            clip->id,
            mAudioClipVolumeDragId,
            mAudioClipVolumeDragging,
            mAudioClipVolumeDragValue,
            [&](float nextVolume) {
                submitProps(clip->filePath, clip->trimStartSeconds, clip->durationSeconds, nextVolume, clip->muted);
            }
        );

        property::separator();
        bool muted = clip->muted;
        if (ImGui::Checkbox("playback.refactorEditor.audio.muted"_tr().c_str(), &muted)) {
            submitProps(clip->filePath, clip->trimStartSeconds, clip->durationSeconds, clip->volume, muted);
        }
        ImGui::EndDisabled();
        property::endCard();
    } else {
        mAudioClipVolumeDragging = false;
        mAudioClipVolumeDragId.clear();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.audio.deleteClip"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::RemoveAudioClip};
        action.id          = track->id;
        action.secondaryId = clip->id;
        ctx.submitAction(std::move(action));
        ctx.selection.selectAudioTrack(track->id);
    }
    if (!editable) drawLockedHint();
    property::endDangerFooter();
    return true;
}

} // namespace playback::editor::ui
