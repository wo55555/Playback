#include "playback/state/editor/EditorViewModel.h"

#include "playback/game/caps/WorldTypes.h"
#include "playback/state/editing/ClipOps.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace playback::state::editor {

namespace {

BlockPickResult raycastBlock(
    game::ITerrainAccessCap&    terrain,
    game::WorldGuard            guard,
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       distance
) {
    game::Vec3 const start{origin[0], origin[1], origin[2]};
    game::Vec3 const end{
        start.x + direction[0] * distance,
        start.y + direction[1] * distance,
        start.z + direction[2] * distance
    };
    auto const  result = terrain.pickBlock(guard, start, end);
    auto const* hit    = std::get_if<game::BlockPickResult>(&result);
    if (!hit || !hit->hit) return {};
    return {
        BlockPickState::Hit,
        {hit->x, hit->y, hit->z}
    };
}

template <typename... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

template <typename... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

[[nodiscard]] float clampFinite(float value, float minVal, float maxVal, float fallback) noexcept {
    return std::isfinite(value) ? std::clamp(value, minVal, maxVal) : fallback;
}

[[nodiscard]] int clampTick(int tick, int totalTicks) noexcept { return std::clamp(tick, 0, std::max(0, totalTicks)); }

[[nodiscard]] std::string defaultHistoryToastMessage(state::EditorHistoryEvent const& event) {
    if (event.kind == state::EditorHistoryEventKind::None) return {};
    std::string prefix = event.kind == state::EditorHistoryEventKind::Undo ? "Undo" : "Redo";
    if (event.steps > 1) {
        prefix += " (" + std::to_string(event.steps) + ")";
    }
    if (!event.label.empty()) {
        prefix += ": " + event.label;
    }
    return prefix;
}

[[nodiscard]] state::EditorAction
makeExportRangeDomainAction(std::optional<int> startTick, std::optional<int> endTick) {
    state::EditorAction action{state::EditorActionType::SetSceneExportRange};
    action.tick          = startTick.value_or(-1);
    action.secondaryTick = endTick.value_or(-1);
    return action;
}

[[nodiscard]] bool exportReadinessEquals(exporting::ExportReadiness const& a, exporting::ExportReadiness const& b) {
    return a.ready == b.ready && a.summary == b.summary && a.issueLangKey == b.issueLangKey;
}

struct HudPreferenceKey {
    visuals::HudElement element;
    char const*         key;
};

constexpr std::array<HudPreferenceKey, visuals::HudElementCount> kHudPreferenceKeys{
    {
     {visuals::HudElement::Chat, "chat"},
     {visuals::HudElement::BossBar, "bossBar"},
     {visuals::HudElement::Title, "title"},
     {visuals::HudElement::Scoreboard, "scoreboard"},
     {visuals::HudElement::ActionBar, "actionBar"},
     {visuals::HudElement::Hotbar, "hotbar"},
     {visuals::HudElement::PlayerNameTags, "playerNameTags"},
     {visuals::HudElement::MobNameTags, "mobNameTags"},
     }
};

} // namespace

EditorViewModel::EditorViewModel(
    configuration::PreferencesStore* prefsStore,
    game::Context*                   context,
    SubmitDomainAction               submitDomainAction
)
: mPreferencesStore(prefsStore),
  mGameHost(context ? &game::host(*context) : nullptr),
  mSubmitDomainAction(std::move(submitDomainAction)) {}

EditorViewModel::EditorViewModel(
    configuration::PreferencesStore* prefsStore,
    game::IPlatformHost&             host,
    SubmitDomainAction               submitDomainAction
)
: mPreferencesStore(prefsStore),
  mGameHost(&host),
  mSubmitDomainAction(std::move(submitDomainAction)) {}

void EditorViewModel::setPreferencesStore(configuration::PreferencesStore* prefsStore) {
    mPreferencesStore = prefsStore;
}

void EditorViewModel::setGameContext(game::Context* context) {
    setPlatformHost(context ? &game::host(*context) : nullptr);
}

void EditorViewModel::setPlatformHost(game::IPlatformHost* host) noexcept {
    if (mPickCancelled) {
        mPickCancelled->store(true, std::memory_order_release);
        mPickCancelled.reset();
    }
    mPendingPick = {};
    ++mPickToken;
    mGameHost = host;
}

void EditorViewModel::setDomainSubmitter(SubmitDomainAction submitDomainAction) {
    mSubmitDomainAction = std::move(submitDomainAction);
}

void EditorViewModel::setTimelineActionHandler(TimelineActionHandler handler) {
    mTimelineActionHandler = std::move(handler);
}

void EditorViewModel::setRuntimeCallbacks(RuntimeCallbacks callbacks) { mCallbacks = std::move(callbacks); }

void EditorViewModel::initialize() {
    configuration::EditorLayoutPreferences const prefs =
        mPreferencesStore ? mPreferencesStore->loadEditorLayout() : configuration::EditorLayoutPreferences{};

    mLastHistoryEventSeq = 0;
    mLastExportState     = exporting::ExportState::Idle;

    mStore.update([&](EditorUiState& s) {
        s.mode                = EditorWorkspaceMode::Edit;
        s.activeModal         = EditorModal::None;
        s.tickInput           = {};
        s.detailsWidthRatio   = clampFinite(prefs.detailsWidthRatio, 0.15f, 0.50f, 0.215f);
        s.timelineHeightRatio = clampFinite(prefs.timelineHeightRatio, 0.15f, 0.65f, 0.281f);
        s.videoAspectRatio    = clampFinite(prefs.videoAspectRatio, 0.25f, 4.0f, 16.0f / 9.0f);
        s.cameraPathVisible   = prefs.cameraPathVisible;
        s.infoOverlayVisible  = prefs.infoOverlayVisible;
        s.autoPreviewEnabled  = prefs.autoPreviewEnabled;
        s.compositionGuides   = core::ui::guides::GuideSet{
              .thirds = prefs.compositionGuidesThirds,
              .centre = prefs.compositionGuidesCentre,
              .safe   = prefs.compositionGuidesSafe,
        };
        s.snapEnabled              = prefs.snapEnabled;
        s.uiScaleTier              = core::ui::uiScaleTierFromName(prefs.uiScaleTierName);
        s.uiScaleFactor            = core::ui::normalizeCustomUiScaleFactor(prefs.uiScaleFactor);
        s.layoutPreference         = prefs.layoutPreference;
        s.simulatedInputMode       = prefs.simulatedInputMode;
        s.compactTimelineExpanded  = prefs.compactTimelineExpanded;
        s.shortcutKeyframeLensMode = prefs.shortcutKeyframeLensFreeCamera ? ShortcutKeyframeLensMode::FreeCamera
                                                                          : ShortcutKeyframeLensMode::MatchPreview;
        s.trackListWidthRatio      = clampFinite(prefs.trackListWidthRatio, 0.05f, 0.60f, 0.18f);
        s.timelineZoomScale        = 1.0f;
        s.timelineHorizontalScroll = 0.0f;
        s.activeReplayPath.clear();
        s.timelineViewPreferences = prefs.timelineViews;

        if (mCallbacks.queryHudElementShown) {
            for (std::size_t i = 0; i < visuals::HudElementCount; ++i) {
                s.hudElementsShown[i] = mCallbacks.queryHudElementShown(static_cast<visuals::HudElement>(i));
            }
        }
        for (auto const& entry : kHudPreferenceKeys) {
            if (auto const it = prefs.hudVisibility.find(entry.key); it != prefs.hudVisibility.end()) {
                s.hudElementsShown[static_cast<std::size_t>(entry.element)] = it->second;
            }
        }
        if (mCallbacks.queryPreviewAudio) {
            s.previewAudio        = mCallbacks.queryPreviewAudio();
            s.previewAudio.volume = clampFinite(s.previewAudio.volume, 0.0f, 1.0f, 1.0f);
        } else {
            if (mCallbacks.queryPreviewAudioMuted) {
                s.previewAudio.muted = mCallbacks.queryPreviewAudioMuted();
            }
            if (mCallbacks.queryPreviewAudioVolume) {
                s.previewAudio.volume = clampFinite(mCallbacks.queryPreviewAudioVolume(), 0.0f, 1.0f, 1.0f);
            }
            if (mCallbacks.queryPreviewAudioSilentWhilePaused) {
                s.previewAudio.silentWhilePaused = mCallbacks.queryPreviewAudioSilentWhilePaused();
            }
        }
        if (prefs.previewAudio) {
            s.previewAudio.muted             = prefs.previewAudio->muted;
            s.previewAudio.volume            = clampFinite(prefs.previewAudio->volume, 0.0f, 1.0f, 1.0f);
            s.previewAudio.silentWhilePaused = prefs.previewAudio->silentWhilePaused;
        }
    });

    auto const& state = uiState();
    if (mCallbacks.onUiScaleTierChanged) {
        mCallbacks.onUiScaleTierChanged(state.uiScaleTier);
    }
    if (mCallbacks.onUiScaleFactorChanged) {
        mCallbacks.onUiScaleFactorChanged(state.uiScaleFactor);
    }
    if (mCallbacks.onLayoutPreferenceChanged) {
        mCallbacks.onLayoutPreferenceChanged(state.layoutPreference);
    }
    if (mCallbacks.onSimulatedInputModeChanged) {
        mCallbacks.onSimulatedInputModeChanged(state.simulatedInputMode);
    }
    if (mCallbacks.onHudElementShownChanged) {
        for (auto const& entry : kHudPreferenceKeys) {
            if (auto const it = prefs.hudVisibility.find(entry.key); it != prefs.hudVisibility.end()) {
                mCallbacks.onHudElementShownChanged(entry.element, it->second);
            }
        }
    }
    if (prefs.previewAudio) {
        if (mCallbacks.onPreviewAudioMutedChanged) {
            mCallbacks.onPreviewAudioMutedChanged(state.previewAudio.muted);
        }
        if (mCallbacks.onPreviewAudioVolumeChanged) {
            mCallbacks.onPreviewAudioVolumeChanged(state.previewAudio.volume);
        }
        if (mCallbacks.onPreviewAudioSilentWhilePausedChanged) {
            mCallbacks.onPreviewAudioSilentWhilePausedChanged(state.previewAudio.silentWhilePaused);
        }
    }
}

void EditorViewModel::savePreferences() {
    if (!mPreferencesStore) return;
    auto const& s = uiState();

    configuration::EditorLayoutPreferences prefs;
    prefs.detailsWidthRatio              = s.detailsWidthRatio;
    prefs.timelineHeightRatio            = s.timelineHeightRatio;
    prefs.videoAspectRatio               = s.videoAspectRatio;
    prefs.cameraPathVisible              = s.cameraPathVisible;
    prefs.infoOverlayVisible             = s.infoOverlayVisible;
    prefs.autoPreviewEnabled             = s.autoPreviewEnabled;
    prefs.compositionGuidesThirds        = s.compositionGuides.thirds;
    prefs.compositionGuidesCentre        = s.compositionGuides.centre;
    prefs.compositionGuidesSafe          = s.compositionGuides.safe;
    prefs.snapEnabled                    = s.snapEnabled;
    prefs.uiScaleTierName                = std::string(core::ui::uiScaleTierName(s.uiScaleTier));
    prefs.uiScaleFactor                  = s.uiScaleFactor;
    prefs.layoutPreference               = s.layoutPreference;
    prefs.simulatedInputMode             = s.simulatedInputMode;
    prefs.compactTimelineExpanded        = s.compactTimelineExpanded;
    prefs.shortcutKeyframeLensFreeCamera = (s.shortcutKeyframeLensMode == ShortcutKeyframeLensMode::FreeCamera);
    prefs.trackListWidthRatio            = s.trackListWidthRatio;
    prefs.timelineViews                  = s.timelineViewPreferences;
    if (!s.activeReplayPath.empty()) {
        prefs.timelineViews.insert_or_assign(
            s.activeReplayPath,
            configuration::TimelineViewPreferences{s.timelineZoomScale, s.timelineHorizontalScroll}
        );
    }
    if (mCallbacks.queryHudElementShown) {
        for (auto const& entry : kHudPreferenceKeys) {
            prefs.hudVisibility.insert_or_assign(entry.key, mCallbacks.queryHudElementShown(entry.element));
        }
    }
    if (mCallbacks.queryPreviewAudioMuted || mCallbacks.queryPreviewAudioVolume
        || mCallbacks.queryPreviewAudioSilentWhilePaused) {
        configuration::PreviewAudioPreferences audioPrefs;
        audioPrefs.muted =
            mCallbacks.queryPreviewAudioMuted ? mCallbacks.queryPreviewAudioMuted() : s.previewAudio.muted;
        audioPrefs.volume =
            mCallbacks.queryPreviewAudioVolume ? mCallbacks.queryPreviewAudioVolume() : s.previewAudio.volume;
        audioPrefs.silentWhilePaused = mCallbacks.queryPreviewAudioSilentWhilePaused
                                         ? mCallbacks.queryPreviewAudioSilentWhilePaused()
                                         : s.previewAudio.silentWhilePaused;
        prefs.previewAudio           = audioPrefs;
    } else if (mCallbacks.queryPreviewAudio) {
        auto const queried = mCallbacks.queryPreviewAudio();
        prefs.previewAudio = configuration::PreviewAudioPreferences{
            .muted             = queried.muted,
            .volume            = queried.volume,
            .silentWhilePaused = queried.silentWhilePaused,
        };
    }
    mPreferencesStore->saveEditorLayout(prefs);
}

void EditorViewModel::setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition pos) {
    if (mCallbacks.onRecordingIndicatorChanged) {
        mCallbacks.onRecordingIndicatorChanged(pos);
    }
    if (mPreferencesStore) {
        mPreferencesStore->saveRecordingIndicator(pos);
    }
}

void EditorViewModel::resetSession() {
    mPendingPick = {};
    savePreferences();

    mFeedback.clearToast();
    mFeedback.dismissError();
    mLastHistoryEventSeq = 0;
    mLastExportState     = exporting::ExportState::Idle;

    mStore.update([&](EditorUiState& s) {
        s.domain = {};
        s.selection.clear();
        s.mode                       = EditorWorkspaceMode::Edit;
        s.activeModal                = EditorModal::None;
        s.tickInput                  = {};
        s.viewportMaximized          = false;
        s.inspectorDrawerOpen        = false;
        s.thirdPersonOrbitModeActive = false;
        s.timelineZoomScale          = 1.0f;
        s.timelineHorizontalScroll   = 0.0f;
        s.exportUi                   = {};
        s.timelineCapabilities       = {};
        s.focusRequest               = {};
        s.exportPresetRequest        = {};
        s.lastTimelineIntent         = {};
        s.feedback                   = mFeedback.state();
        s.activeReplayPath.clear();
        s.timelineViewPreferences.clear();
    });
}

void EditorViewModel::syncDomainState(state::EditorState const& domain, float dtSeconds) {
    EditorWorkspaceMode const nextMode =
        exporting::isExportActive(domain.exportStatus.state) ? EditorWorkspaceMode::Render : EditorWorkspaceMode::Edit;

    if (nextMode == EditorWorkspaceMode::Render) {
        mFeedback.clearToast();
    }

    bool const exportJustCompleted =
        exporting::isExportActive(mLastExportState) && domain.exportStatus.state == exporting::ExportState::Completed;

    if (domain.exportStatus.state == exporting::ExportState::Faulted
        && mLastExportState != exporting::ExportState::Faulted) {
        // Always open, even with an empty message and ExportError::None. FeedbackOverlay
        // titles an empty title as the translated export-failed string and skips an empty body.
        mFeedback.showError({}, domain.exportStatus.message);
    }
    mLastExportState = domain.exportStatus.state;

    if (domain.historyEvent.seq != mLastHistoryEventSeq) {
        mLastHistoryEventSeq = domain.historyEvent.seq;
        if (domain.historyEvent.kind != state::EditorHistoryEventKind::None
            && nextMode != EditorWorkspaceMode::Render) {
            std::string message = mCallbacks.formatHistoryToast ? mCallbacks.formatHistoryToast(domain.historyEvent)
                                                                : defaultHistoryToastMessage(domain.historyEvent);
            if (!message.empty()) {
                mFeedback.showToast(std::move(message));
            }
        }
    }

    mFeedback.tick(dtSeconds);

    std::string const incomingReplayPath = domain.project ? domain.project->projectPath : std::string{};

    mStore.update([&](EditorUiState& s) {
        s.domain = domain;
        s.mode   = nextMode;
        if (nextMode == EditorWorkspaceMode::Render) {
            s.activeModal    = EditorModal::None;
            s.tickInput.open = false;
        } else if (exportJustCompleted) {
            s.exportUi.hasLastCompletedExport = true;
            s.exportUi.lastCompletedExport    = domain.exportStatus;
            s.activeModal                     = EditorModal::ExportReceipt;
            s.inspectorDrawerOpen             = false;
            s.tickInput.open                  = false;
        }
        s.thirdPersonOrbitModeActive = domain.editorVisible && domain.followingRecordedPlayer
                                    && domain.followThirdPerson && (nextMode == EditorWorkspaceMode::Edit);

        if (incomingReplayPath != s.activeReplayPath) {
            if (!s.activeReplayPath.empty()) {
                s.timelineViewPreferences.insert_or_assign(
                    s.activeReplayPath,
                    configuration::TimelineViewPreferences{s.timelineZoomScale, s.timelineHorizontalScroll}
                );
            }
            s.activeReplayPath = incomingReplayPath;
            s.selection.clear();
            auto const it = s.timelineViewPreferences.find(s.activeReplayPath);
            if (!s.activeReplayPath.empty() && it != s.timelineViewPreferences.end()) {
                s.timelineZoomScale = clampFinite(it->second.zoomScale, 1.0f, 20.0f, 1.0f);
                s.timelineHorizontalScroll =
                    std::max(0.0f, std::isfinite(it->second.horizontalScroll) ? it->second.horizontalScroll : 0.0f);
            } else {
                s.timelineZoomScale        = 1.0f;
                s.timelineHorizontalScroll = 0.0f;
            }
        } else if (s.domain.project) {
            s.selection.pruneInvalid(*s.domain.project);
        }

        s.feedback = mFeedback.state();
    });
}

void EditorViewModel::dispatch(EditorUiAction const& action) {
    std::optional<state::EditorAction>                  pendingDomainAction;
    std::optional<TimelineIntent>                       pendingTimelineIntent;
    bool                                                shouldSavePrefs = false;
    std::optional<core::ui::UiScaleTier>                changedUiScaleTier;
    std::optional<float>                                changedUiScaleFactor;
    std::optional<core::ui::LayoutPreference>           changedLayoutPref;
    bool                                                notifySimulatedInput = false;
    std::optional<core::ui::InputMode>                  changedSimulatedInput;
    std::optional<std::pair<visuals::HudElement, bool>> changedHudElement;
    std::optional<bool>                                 changedAudioMuted;
    std::optional<float>                                changedAudioVolume;
    std::optional<bool>                                 changedAudioSilent;
    bool                                                notifyExportRange = false;
    std::optional<int>                                  exportRangeStart;
    std::optional<int>                                  exportRangeEnd;
    std::optional<std::pair<bool, int>>                 markExportArg;
    bool                                                notifyClearExport = false;

    mStore.update([&](EditorUiState& s) {
        auto emitTimelineIntent = [&](TimelineIntent::Kind kind, int tickArg = 0) {
            s.lastTimelineIntent  = TimelineIntent{++mIntentSeq, kind, tickArg};
            pendingTimelineIntent = s.lastTimelineIntent;
            return true;
        };

        auto applySeekTo = [&](int tick) {
            emitTimelineIntent(TimelineIntent::Kind::SeekTo, tick);
            if (!mTimelineActionHandler) {
                state::EditorAction domainAct{state::EditorActionType::Seek};
                domainAct.tick      = clampTick(tick, s.domain.totalTicks);
                pendingDomainAction = std::move(domainAct);
            }
            return true;
        };

        auto applySetExportRange = [&](std::optional<int> startTick, std::optional<int> endTick) {
            bool const changed   = (s.exportUi.startTick != startTick) || (s.exportUi.endTick != endTick);
            s.exportUi.startTick = startTick;
            s.exportUi.endTick   = endTick;
            if (mCallbacks.onExportRangeChanged) {
                notifyExportRange = true;
                exportRangeStart  = startTick;
                exportRangeEnd    = endTick;
            } else {
                pendingDomainAction = makeExportRangeDomainAction(startTick, endTick);
            }
            return changed;
        };

        auto openModal = [&](EditorModal modal) {
            bool const changed = (s.activeModal != modal) || s.inspectorDrawerOpen || s.tickInput.open;
            if (!changed) return false;
            s.activeModal         = modal;
            s.inspectorDrawerOpen = false;
            s.tickInput.open      = false;
            return true;
        };

        return std::visit(
            Overloaded{
                // Playback & Domain
                [&](actions::SeekTo const& act) { return applySeekTo(act.tick); },
                [&](actions::SeekRelative const& act) {
                    emitTimelineIntent(TimelineIntent::Kind::SeekRelative, act.tickDelta);
                    if (!mTimelineActionHandler) {
                        state::EditorAction domainAct{state::EditorActionType::Seek};
                        domainAct.tick      = clampTick(s.domain.currentTick + act.tickDelta, s.domain.totalTicks);
                        pendingDomainAction = std::move(domainAct);
                    }
                    return true;
                },
                [&](actions::Undo const& act) {
                    state::EditorAction domainAct{state::EditorActionType::UndoEditorEdit};
                    domainAct.historySteps = std::max<std::size_t>(1, act.steps);
                    pendingDomainAction    = std::move(domainAct);
                    return false;
                },
                [&](actions::Redo const& act) {
                    state::EditorAction domainAct{state::EditorActionType::RedoEditorEdit};
                    domainAct.historySteps = std::max<std::size_t>(1, act.steps);
                    pendingDomainAction    = std::move(domainAct);
                    return false;
                },
                [&](actions::SubmitDomain const& act) {
                    pendingDomainAction = act.action;
                    return false;
                },
                [&](actions::SelectCameraByIndex const& act) {
                    auto const project = s.domain.project;
                    if (!project || act.index >= project->cameras.size()) return false;
                    auto const& camera = project->cameras[act.index];
                    s.selection.select(state::editing::model::SelectedCamera{camera.id});
                    state::EditorAction domainAct{state::EditorActionType::SetPreviewCamera};
                    domainAct.id        = camera.id;
                    pendingDomainAction = std::move(domainAct);
                    return true;
                },

                // Viewport & View Prefs
                [&](actions::SetViewportMaximized const& act) {
                    if (s.viewportMaximized == act.maximized) return false;
                    s.viewportMaximized = act.maximized;
                    return true;
                },
                [&](actions::ToggleViewportMaximized const&) {
                    s.viewportMaximized = !s.viewportMaximized;
                    return true;
                },
                [&](actions::SetCameraPathVisible const& act) {
                    if (s.cameraPathVisible == act.visible) return false;
                    s.cameraPathVisible = act.visible;
                    shouldSavePrefs     = true;
                    return true;
                },
                [&](actions::ToggleCameraPath const&) {
                    s.cameraPathVisible = !s.cameraPathVisible;
                    shouldSavePrefs     = true;
                    return true;
                },
                [&](actions::SetInfoOverlayVisible const& act) {
                    if (s.infoOverlayVisible == act.visible) return false;
                    s.infoOverlayVisible = act.visible;
                    shouldSavePrefs      = true;
                    return true;
                },
                [&](actions::SetAutoPreviewEnabled const& act) {
                    if (s.autoPreviewEnabled == act.enabled) return false;
                    s.autoPreviewEnabled = act.enabled;
                    shouldSavePrefs      = true;
                    return true;
                },
                [&](actions::SetCompositionGuides const& act) {
                    if (s.compositionGuides == act.guides) return false;
                    s.compositionGuides = act.guides;
                    shouldSavePrefs     = true;
                    return true;
                },
                [&](actions::SetSnapEnabled const& act) {
                    if (s.snapEnabled == act.enabled) return false;
                    s.snapEnabled   = act.enabled;
                    shouldSavePrefs = true;
                    return true;
                },
                [&](actions::SetVideoAspectRatio const& act) {
                    float const clamped = clampFinite(act.ratio, 0.25f, 4.0f, s.videoAspectRatio);
                    if (s.videoAspectRatio == clamped) return false;
                    s.videoAspectRatio = clamped;
                    shouldSavePrefs    = true;
                    return true;
                },
                [&](actions::SetDetailsWidthRatio const& act) {
                    float const clamped = clampFinite(act.ratio, 0.15f, 0.50f, s.detailsWidthRatio);
                    bool const  changed = (s.detailsWidthRatio != clamped);
                    s.detailsWidthRatio = clamped;
                    shouldSavePrefs     = act.commit;
                    return changed;
                },
                [&](actions::SetTimelineHeightRatio const& act) {
                    float const clamped   = clampFinite(act.ratio, 0.15f, 0.65f, s.timelineHeightRatio);
                    bool const  changed   = (s.timelineHeightRatio != clamped);
                    s.timelineHeightRatio = clamped;
                    shouldSavePrefs       = act.commit;
                    return changed;
                },
                [&](actions::SetTimelineViewMetrics const& act) {
                    float const clampedTrack =
                        clampFinite(act.trackListWidthRatio, 0.05f, 0.60f, s.trackListWidthRatio);
                    float const clampedZoom   = clampFinite(act.zoomScale, 1.0f, 20.0f, s.timelineZoomScale);
                    float const clampedScroll = std::isfinite(act.horizontalScroll)
                                                  ? std::max(0.0f, act.horizontalScroll)
                                                  : s.timelineHorizontalScroll;
                    bool const changed = (s.trackListWidthRatio != clampedTrack) || (s.timelineZoomScale != clampedZoom)
                                      || (s.timelineHorizontalScroll != clampedScroll);
                    s.trackListWidthRatio      = clampedTrack;
                    s.timelineZoomScale        = clampedZoom;
                    s.timelineHorizontalScroll = clampedScroll;
                    if (!s.activeReplayPath.empty()) {
                        s.timelineViewPreferences.insert_or_assign(
                            s.activeReplayPath,
                            configuration::TimelineViewPreferences{clampedZoom, clampedScroll}
                        );
                    }
                    shouldSavePrefs = act.commit;
                    return changed;
                },

                // Adaptive UI & Tools
                [&](actions::SetUiScaleTier const& act) {
                    bool const tierChanged   = (s.uiScaleTier != act.tier);
                    bool const factorChanged = (s.uiScaleFactor != 0.0f);
                    if (!tierChanged && !factorChanged) return false;
                    if (tierChanged) {
                        s.uiScaleTier      = act.tier;
                        changedUiScaleTier = act.tier;
                    }
                    if (factorChanged) {
                        s.uiScaleFactor      = 0.0f;
                        changedUiScaleFactor = 0.0f;
                    }
                    shouldSavePrefs = true;
                    return true;
                },
                [&](actions::SetUiScaleFactor const& act) {
                    float const normalized = core::ui::normalizeCustomUiScaleFactor(act.factor);
                    if (s.uiScaleFactor == normalized) return false;
                    s.uiScaleFactor      = normalized;
                    changedUiScaleFactor = normalized;
                    shouldSavePrefs      = true;
                    return true;
                },
                [&](actions::SetLayoutPreference const& act) {
                    if (s.layoutPreference == act.preference) return false;
                    s.layoutPreference = act.preference;
                    changedLayoutPref  = act.preference;
                    shouldSavePrefs    = true;
                    return true;
                },
                [&](actions::SetSimulatedInputMode const& act) {
                    if (s.simulatedInputMode == act.mode) return false;
                    s.simulatedInputMode  = act.mode;
                    notifySimulatedInput  = true;
                    changedSimulatedInput = act.mode;
                    shouldSavePrefs       = true;
                    return true;
                },
                [&](actions::SetInspectorDrawerOpen const& act) {
                    if (s.inspectorDrawerOpen == act.open) return false;
                    s.inspectorDrawerOpen = act.open;
                    return true;
                },
                [&](actions::SetCompactTimelineExpanded const& act) {
                    if (s.compactTimelineExpanded == act.expanded) return false;
                    s.compactTimelineExpanded = act.expanded;
                    shouldSavePrefs           = true;
                    return true;
                },
                [&](actions::SetCompactTimelineHidden const& act) {
                    if (s.compactTimelineHidden == act.hidden) return false;
                    s.compactTimelineHidden = act.hidden;
                    return true;
                },
                [&](actions::ToggleCompactTimelineHidden const&) {
                    s.compactTimelineHidden = !s.compactTimelineHidden;
                    return true;
                },
                [&](actions::SetInspectorPage const& act) {
                    if (s.inspectorPage == act.page) return false;
                    s.inspectorPage = act.page;
                    return true;
                },
                [&](actions::SetTimelineTool const& act) {
                    if (s.timelineTool == act.tool) return false;
                    s.timelineTool = act.tool;
                    return true;
                },
                [&](actions::SetShortcutKeyframeLensMode const& act) {
                    if (s.shortcutKeyframeLensMode == act.mode) return false;
                    s.shortcutKeyframeLensMode = act.mode;
                    shouldSavePrefs            = true;
                    return true;
                },

                // Modals & Native Tick Input
                [&](actions::OpenSettingsModal const&) { return openModal(EditorModal::Settings); },
                [&](actions::OpenExportReceiptModal const&) { return openModal(EditorModal::ExportReceipt); },
                [&](actions::OpenCompactMenu const&) { return openModal(EditorModal::CompactMenu); },
                [&](actions::CloseActiveModal const&) {
                    if (s.activeModal == EditorModal::None) return false;
                    s.activeModal         = EditorModal::None;
                    s.inspectorDrawerOpen = false;
                    return true;
                },
                [&](actions::OpenTickInput const& act) {
                    int const            minTick = std::min(act.minTick, act.maxTick);
                    int const            maxTick = std::max(act.minTick, act.maxTick);
                    int const            clamped = std::clamp(act.currentTick, minTick, maxTick);
                    TickInputState const next{true, act.target, clamped, clamped, minTick, maxTick};
                    if (s.tickInput == next) return false;
                    s.tickInput = next;
                    return true;
                },
                [&](actions::UpdateTickInputDraft const& act) {
                    if (!s.tickInput.open || s.tickInput.draftTick == act.draftTick) return false;
                    s.tickInput.draftTick = act.draftTick;
                    return true;
                },
                [&](actions::ConfirmTickInput const&) {
                    if (!s.tickInput.open) return false;
                    int const             minTick = std::min(s.tickInput.minTick, s.tickInput.maxTick);
                    int const             maxTick = std::max(s.tickInput.minTick, s.tickInput.maxTick);
                    int const             clamped = std::clamp(s.tickInput.draftTick, minTick, maxTick);
                    TickInputTarget const target  = s.tickInput.target;
                    s.tickInput.open              = false;
                    if (target == TickInputTarget::Playhead) {
                        return applySeekTo(clamped);
                    }
                    int inTick  = std::clamp(s.exportUi.startTick.value_or(minTick), minTick, maxTick);
                    int outTick = std::clamp(s.exportUi.endTick.value_or(maxTick), minTick, maxTick);
                    if (target == TickInputTarget::ExportIn) {
                        inTick = clamped;
                    } else {
                        outTick = clamped;
                    }
                    if (inTick > outTick) {
                        std::swap(inTick, outTick);
                    }
                    if (inTick == outTick && maxTick > minTick) {
                        if (outTick < maxTick) {
                            outTick = inTick + 1;
                        } else {
                            inTick = outTick - 1;
                        }
                    }
                    applySetExportRange(inTick, outTick);
                    return true;
                },
                [&](actions::CancelTickInput const&) {
                    if (!s.tickInput.open) return false;
                    s.tickInput.open      = false;
                    s.tickInput.draftTick = s.tickInput.originTick;
                    return true;
                },

                // Export & Range
                [&](actions::OpenExportDialog const&) {
                    if (!state::editor::canOpenExport(s)) return false;
                    s.activeModal         = EditorModal::Export;
                    s.inspectorDrawerOpen = false;
                    s.tickInput.open      = false;
                    s.exportPresetRequest =
                        ExportPresetRequest{++mExportPresetSeq, ExportPresetRequest::Kind::Default, {}};
                    return true;
                },
                [&](actions::OpenExportSingleClip const& act) {
                    if (!state::editor::canOpenExport(s)) return false;
                    s.activeModal         = EditorModal::Export;
                    s.inspectorDrawerOpen = false;
                    s.tickInput.open      = false;
                    s.exportPresetRequest = ExportPresetRequest{
                        ++mExportPresetSeq,
                        ExportPresetRequest::Kind::SingleClip,
                        act.clipId,
                    };
                    return true;
                },
                [&](actions::OpenExportScene const& act) {
                    if (!state::editor::canOpenExport(s)) return false;
                    s.activeModal         = EditorModal::Export;
                    s.inspectorDrawerOpen = false;
                    s.tickInput.open      = false;
                    s.exportPresetRequest = ExportPresetRequest{
                        ++mExportPresetSeq,
                        ExportPresetRequest::Kind::Scene,
                        act.sceneId,
                    };
                    return true;
                },
                [&](actions::SetExportRange const& act) { return applySetExportRange(act.startTick, act.endTick); },
                [&](actions::MarkExportPoint const& act) {
                    if (mCallbacks.onMarkExportPoint) {
                        markExportArg = std::make_pair(act.isStart, act.tick);
                        return false;
                    }
                    int const totalTicks = std::max(0, s.domain.totalTicks);
                    if (totalTicks <= 0) return false;
                    int const tick  = clampTick(act.tick, totalTicks);
                    int       start = s.exportUi.startTick.value_or(0);
                    int       end   = s.exportUi.endTick.value_or(totalTicks);
                    start           = std::clamp(start, 0, totalTicks);
                    end             = std::clamp(end, 0, totalTicks);
                    if (act.isStart) {
                        if (tick >= end) end = totalTicks;
                        start = tick;
                    } else {
                        if (tick <= start) start = 0;
                        end = tick;
                    }
                    std::optional<int> nextStart;
                    std::optional<int> nextEnd;
                    if (!(start >= end || (start <= 0 && end >= totalTicks))) {
                        nextStart = start;
                        nextEnd   = end;
                    }
                    bool const changed   = (s.exportUi.startTick != nextStart) || (s.exportUi.endTick != nextEnd);
                    s.exportUi.startTick = nextStart;
                    s.exportUi.endTick   = nextEnd;
                    pendingDomainAction  = makeExportRangeDomainAction(nextStart, nextEnd);
                    return changed;
                },
                [&](actions::ClearExportRange const&) {
                    bool const changed = s.exportUi.startTick.has_value() || s.exportUi.endTick.has_value();
                    s.exportUi.startTick.reset();
                    s.exportUi.endTick.reset();
                    if (mCallbacks.onClearExportRange) {
                        notifyClearExport = true;
                    } else {
                        pendingDomainAction = makeExportRangeDomainAction(std::nullopt, std::nullopt);
                    }
                    return changed;
                },
                [&](actions::SyncExportState const& act) {
                    bool const changed = (s.exportUi.startTick != act.startTick) || (s.exportUi.endTick != act.endTick)
                                      || (s.exportUi.fps != act.fps)
                                      || !exportReadinessEquals(s.exportUi.readiness, act.readiness);
                    if (!changed) return false;
                    s.exportUi.startTick = act.startTick;
                    s.exportUi.endTick   = act.endTick;
                    s.exportUi.fps       = act.fps;
                    s.exportUi.readiness = act.readiness;
                    return true;
                },

                // HUD & Preview Audio
                [&](actions::SetHudElementShown const& act) {
                    auto const index = static_cast<std::size_t>(act.element);
                    if (index >= s.hudElementsShown.size() || s.hudElementsShown[index] == act.shown) {
                        return false;
                    }
                    s.hudElementsShown[index] = act.shown;
                    changedHudElement         = std::make_pair(act.element, act.shown);
                    shouldSavePrefs           = true;
                    return true;
                },
                [&](actions::SetPreviewAudioMuted const& act) {
                    if (s.previewAudio.muted == act.muted) return false;
                    s.previewAudio.muted = act.muted;
                    changedAudioMuted    = act.muted;
                    shouldSavePrefs      = true;
                    return true;
                },
                [&](actions::SetPreviewAudioVolume const& act) {
                    float const clamped   = clampFinite(act.volume, 0.0f, 1.0f, s.previewAudio.volume);
                    bool const  changed   = (s.previewAudio.volume != clamped);
                    s.previewAudio.volume = clamped;
                    changedAudioVolume    = clamped;
                    shouldSavePrefs       = act.commit;
                    return changed;
                },
                [&](actions::SetPreviewSilentWhilePaused const& act) {
                    if (s.previewAudio.silentWhilePaused == act.silent) return false;
                    s.previewAudio.silentWhilePaused = act.silent;
                    changedAudioSilent               = act.silent;
                    shouldSavePrefs                  = true;
                    return true;
                },

                // Camera & Orbit
                [&](actions::AdjustThirdPersonOrbit const& act) {
                    state::EditorAction domainAct{state::EditorActionType::AdjustThirdPersonOrbit};
                    domainAct.orbitDeltaYaw      = act.deltaYaw;
                    domainAct.orbitDeltaPitch    = act.deltaPitch;
                    domainAct.orbitDeltaDistance = act.deltaDistance;
                    pendingDomainAction          = std::move(domainAct);
                    return false;
                },
                [&](actions::ResetThirdPersonOrbit const&) {
                    pendingDomainAction = state::EditorAction{state::EditorActionType::ResetThirdPersonOrbit};
                    return false;
                },
                [&](actions::AdjustFreeCamera const& act) {
                    state::EditorAction domainAct{state::EditorActionType::AdjustFreeCamera};
                    domainAct.freeCamForward    = act.forward;
                    domainAct.freeCamRight      = act.right;
                    domainAct.freeCamUp         = act.up;
                    domainAct.freeCamDeltaYaw   = act.deltaYaw;
                    domainAct.freeCamDeltaPitch = act.deltaPitch;
                    domainAct.freeCamDeltaRoll  = act.deltaRoll;
                    domainAct.freeCamResetRoll  = act.resetRoll;
                    pendingDomainAction         = std::move(domainAct);
                    return false;
                },

                // Timeline & Clips & Selection
                [&](actions::DeleteSelection const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::DeleteSelection);
                },
                [&](actions::AddKeyframeAtPlayhead const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::AddKeyframeAtPlayhead);
                },
                [&](actions::AddCameraKeyframeAtPlayhead const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::AddCameraKeyframeAtPlayhead);
                },
                [&](actions::SelectAllKeyframes const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::SelectAllKeyframes);
                },
                [&](actions::CopySelection const&) { return emitTimelineIntent(TimelineIntent::Kind::CopySelection); },
                [&](actions::PasteAtPlayhead const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::PasteAtPlayhead);
                },
                [&](actions::AddMarkerAtPlayhead const&) {
                    emitTimelineIntent(TimelineIntent::Kind::AddMarkerAtPlayhead);
                    if (!mTimelineActionHandler) {
                        state::EditorAction domainAct{state::EditorActionType::AddMarker};
                        domainAct.tick      = clampTick(s.domain.currentTick, s.domain.totalTicks);
                        pendingDomainAction = std::move(domainAct);
                    }
                    return true;
                },
                [&](actions::SplitClipAtPlayhead const&) {
                    return emitTimelineIntent(TimelineIntent::Kind::SplitClipAtPlayhead);
                },
                [&](actions::TrimClipAtPlayhead const& act) {
                    return emitTimelineIntent(
                        act.trimIn ? TimelineIntent::Kind::TrimClipInAtPlayhead
                                   : TimelineIntent::Kind::TrimClipOutAtPlayhead
                    );
                },
                [&](actions::ToggleSelectedClipExport const& act) {
                    auto const project = s.domain.project;
                    if (!project) return false;
                    // A negative tick means "no pending drag-seek": fall back to the domain playhead.
                    // Callers that captured the timeline's pending display tick pass it explicitly.
                    int const                     playheadTick = act.tick < 0 ? s.domain.currentTick : act.tick;
                    int const                     tick         = clampTick(playheadTick, s.domain.totalTicks);
                    static std::vector<int> const emptyTransitions;
                    auto const&                   transitions = s.domain.cameraTimeline
                                                                  ? s.domain.cameraTimeline->dimensionTransitionTicks()
                                                                  : emptyTransitions;
                    auto const                    hit         = state::editing::ClipOps::resolveExportToggleClip(
                        *project,
                        s.selection,
                        tick,
                        s.domain.totalTicks,
                        transitions
                    );
                    if (!hit || hit.camera->locked) return false;
                    state::EditorAction domainAct{state::EditorActionType::SetClipExportEnabled};
                    domainAct.id        = hit.clip->id;
                    domainAct.value     = !hit.clip->exportEnabled;
                    pendingDomainAction = std::move(domainAct);
                    // The store commits this update only when the visitor returns true. Returning false
                    // rolls the whole update back and drops the domain action queued above.
                    return true;
                },
                [&](actions::ZoomTimelineIn const&) { return emitTimelineIntent(TimelineIntent::Kind::ZoomIn); },
                [&](actions::ZoomTimelineOut const&) { return emitTimelineIntent(TimelineIntent::Kind::ZoomOut); },
                [&](actions::ResetTimelineZoom const&) { return emitTimelineIntent(TimelineIntent::Kind::ResetZoom); },
                [&](actions::SyncTimelineCapabilities const& act) {
                    if (s.timelineCapabilities == act.capabilities) return false;
                    s.timelineCapabilities = act.capabilities;
                    return true;
                },

                // Inspector Focus
                [&](actions::ShowSelectionInspector const&) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    return true;
                },
                [&](actions::FocusCameraKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::CameraKeyframe,
                        act.cameraId,
                        act.tick,
                    };
                    return true;
                },
                [&](actions::FocusSpeedKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::SpeedKeyframe,
                               {},
                        act.tick,
                    };
                    return true;
                },
                [&](actions::FocusFreezeKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::FreezeKeyframe,
                               {},
                        act.tick,
                    };
                    return true;
                },
                [&](actions::FocusTimelapseKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::TimelapseKeyframe,
                               {},
                        act.tick,
                    };
                    return true;
                },
                [&](actions::FocusTimeOfDayKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::TimeOfDayKeyframe,
                               {},
                        act.tick,
                    };
                    return true;
                },
                [&](actions::FocusWeatherKeyframe const& act) {
                    s.inspectorPage       = InspectorPage::Selection;
                    s.inspectorDrawerOpen = true;
                    s.focusRequest        = InspectorFocusRequest{
                        ++mFocusSeq,
                        InspectorFocusRequest::Target::WeatherKeyframe,
                               {},
                        act.tick,
                    };
                    return true;
                },

                // Feedback
                [&](actions::ShowToast const& act) {
                    mFeedback.showToast(act.message, act.durationSeconds, act.severity);
                    s.feedback = mFeedback.state();
                    return true;
                },
                [&](actions::ClearToast const&) {
                    auto const before = mFeedback.store().version();
                    mFeedback.clearToast();
                    if (mFeedback.store().version() == before) return false;
                    s.feedback = mFeedback.state();
                    return true;
                },
                [&](actions::ShowError const& act) {
                    mFeedback.showError(act.title, act.message);
                    s.feedback = mFeedback.state();
                    return true;
                },
                [&](actions::DismissError const&) {
                    auto const before = mFeedback.store().version();
                    mFeedback.dismissError();
                    if (mFeedback.store().version() == before) return false;
                    s.feedback = mFeedback.state();
                    return true;
                },
            },
            action
        );
    });

    if (changedUiScaleTier && mCallbacks.onUiScaleTierChanged) {
        mCallbacks.onUiScaleTierChanged(*changedUiScaleTier);
    }
    if (changedUiScaleFactor && mCallbacks.onUiScaleFactorChanged) {
        mCallbacks.onUiScaleFactorChanged(*changedUiScaleFactor);
    }
    if (changedLayoutPref && mCallbacks.onLayoutPreferenceChanged) {
        mCallbacks.onLayoutPreferenceChanged(*changedLayoutPref);
    }
    if (notifySimulatedInput && mCallbacks.onSimulatedInputModeChanged) {
        mCallbacks.onSimulatedInputModeChanged(changedSimulatedInput);
    }
    if (changedHudElement && mCallbacks.onHudElementShownChanged) {
        mCallbacks.onHudElementShownChanged(changedHudElement->first, changedHudElement->second);
    }
    if (changedAudioMuted && mCallbacks.onPreviewAudioMutedChanged) {
        mCallbacks.onPreviewAudioMutedChanged(*changedAudioMuted);
    }
    if (changedAudioVolume && mCallbacks.onPreviewAudioVolumeChanged) {
        mCallbacks.onPreviewAudioVolumeChanged(*changedAudioVolume);
    }
    if (changedAudioSilent && mCallbacks.onPreviewAudioSilentWhilePausedChanged) {
        mCallbacks.onPreviewAudioSilentWhilePausedChanged(*changedAudioSilent);
    }
    if (notifyExportRange && mCallbacks.onExportRangeChanged) {
        mCallbacks.onExportRangeChanged(exportRangeStart, exportRangeEnd);
    }
    if (markExportArg && mCallbacks.onMarkExportPoint) {
        mCallbacks.onMarkExportPoint(markExportArg->first, markExportArg->second);
    }
    if (notifyClearExport && mCallbacks.onClearExportRange) {
        mCallbacks.onClearExportRange();
    }
    if (shouldSavePrefs) {
        savePreferences();
    }
    if (pendingTimelineIntent && mTimelineActionHandler) {
        mTimelineActionHandler(*pendingTimelineIntent);
    }
    if (pendingDomainAction && mSubmitDomainAction) {
        mSubmitDomainAction(std::move(*pendingDomainAction));
    }
}

EditorUiState const& EditorViewModel::uiState() const noexcept { return mStore.value(); }

bool EditorViewModel::canOpenExport() const noexcept { return state::editor::canOpenExport(uiState()); }

core::util::StateStore<EditorUiState> const& EditorViewModel::store() const noexcept { return mStore; }

state::editing::model::SelectionModel& EditorViewModel::selection() noexcept {
    return const_cast<state::editing::model::SelectionModel&>(mStore.value().selection);
}

state::editing::model::SelectionModel const& EditorViewModel::selection() const noexcept {
    return mStore.value().selection;
}

std::optional<std::array<int, 3>> EditorViewModel::pickBlock(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    if (!mGameHost) return std::nullopt;
    auto const guard  = mGameHost->clientSession().sessionState().guard;
    auto const result = raycastBlock(mGameHost->terrain(), guard, origin, direction, maxDistance);
    if (result.state != BlockPickState::Hit) return std::nullopt;
    return result.blockPos;
}

std::uint64_t EditorViewModel::requestBlockPick(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) {
    if (!mGameHost) return 0;
    auto const guard     = mGameHost->clientSession().sessionState().guard;
    auto       promise   = std::make_shared<std::promise<BlockPickResult>>();
    auto       cancelled = std::make_shared<std::atomic_bool>(false);
    auto const ticket    = mGameHost->clientSession().postToGameThread(
        guard,
        [host = mGameHost, guard, origin, direction, maxDistance, promise, cancelled] {
            if (cancelled->load(std::memory_order_acquire)) {
                promise->set_value({});
                return;
            }
            promise->set_value(raycastBlock(host->terrain(), guard, origin, direction, maxDistance));
        },
        [promise](game::TaskOutcome outcome) {
            if (outcome != game::TaskOutcome::Executed) promise->set_value({});
        }
    );
    if (!game::isOk(ticket)) return 0;
    if (mPickCancelled) {
        mPickCancelled->store(true, std::memory_order_release);
    }
    mPickCancelled = std::move(cancelled);
    mPendingPick   = promise->get_future().share();
    return ++mPickToken;
}

BlockPickResult EditorViewModel::pollBlockPick(std::uint64_t token) const {
    if (token != mPickToken || !mPendingPick.valid()) return {};
    if (mPendingPick.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return {BlockPickState::Pending};
    return mPendingPick.get();
}

} // namespace playback::state::editor
