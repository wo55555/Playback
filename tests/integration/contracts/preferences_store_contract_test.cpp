#include "playback/ports/IPreferencesStore.h"

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "playback/state/editor/EditorUiAction.h"
#include "playback/state/editor/EditorViewModel.h"

#include "testing/builders/test_data_builders.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_preferences_store.h"
#include "testing/test_framework.h"

namespace playback::ports {
namespace {

using EditorViewModel          = playback::state::editor::EditorViewModel;
using ShortcutKeyframeLensMode = playback::state::editor::ShortcutKeyframeLensMode;
namespace actions              = playback::state::editor::actions;
using playback::testing::builders::makeSampleEditorState;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::FakePreferencesStore;
using playback::testing::fakes::ScopedFakePlatformHost;

TEST(PreferencesStoreContractTest, StoreLoadSaveAndHooksContract) {
    FakePreferencesStore store;
    IPreferencesStore&   port = store;

    auto const defaults = port.loadEditorLayout();
    EXPECT_NEAR(defaults.detailsWidthRatio, 0.215f, 1e-4f);
    EXPECT_NEAR(defaults.timelineHeightRatio, 0.281f, 1e-4f);
    EXPECT_TRUE(defaults.cameraPathVisible);
    EXPECT_FALSE(defaults.infoOverlayVisible);
    EXPECT_TRUE(defaults.hudVisibility.empty());
    EXPECT_FALSE(defaults.previewAudio.has_value());
    EXPECT_EQ(store.loadEditorLayoutCalls, 1);

    EditorLayoutPreferences updated;
    updated.detailsWidthRatio                  = 0.31f;
    updated.timelineHeightRatio                = 0.38f;
    updated.videoAspectRatio                   = 4.0f / 3.0f;
    updated.cameraPathVisible                  = false;
    updated.infoOverlayVisible                 = false;
    updated.autoPreviewEnabled                 = false;
    updated.compositionGuidesThirds            = true;
    updated.compositionGuidesCentre            = true;
    updated.compositionGuidesSafe              = true;
    updated.snapEnabled                        = false;
    updated.uiScaleTierName                    = "large";
    updated.layoutPreference                   = playback::core::ui::LayoutPreference::ForceCompactTouch;
    updated.simulatedInputMode                 = InputMode::Touch;
    updated.compactTimelineExpanded            = true;
    updated.shortcutKeyframeLensFreeCamera     = true;
    updated.trackListWidthRatio                = 0.24f;
    updated.timelineViews["replay_a.playback"] = TimelineViewPreferences{3.5f, 42.0f};
    updated.hudVisibility["chat"]              = false;
    updated.hudVisibility["hotbar"]            = true;
    updated.previewAudio                       = PreviewAudioPreferences{true, 0.45f, false};
    port.saveEditorLayout(updated);
    EXPECT_EQ(store.saveEditorLayoutCalls, 1);

    auto const reloaded = port.loadEditorLayout();
    EXPECT_NEAR(reloaded.detailsWidthRatio, 0.31f, 1e-4f);
    EXPECT_NEAR(reloaded.timelineHeightRatio, 0.38f, 1e-4f);
    EXPECT_NEAR(reloaded.videoAspectRatio, 4.0f / 3.0f, 1e-4f);
    EXPECT_FALSE(reloaded.cameraPathVisible);
    EXPECT_FALSE(reloaded.infoOverlayVisible);
    EXPECT_FALSE(reloaded.autoPreviewEnabled);
    EXPECT_TRUE(reloaded.compositionGuidesThirds);
    EXPECT_TRUE(reloaded.compositionGuidesCentre);
    EXPECT_TRUE(reloaded.compositionGuidesSafe);
    EXPECT_FALSE(reloaded.snapEnabled);
    EXPECT_EQ(reloaded.uiScaleTierName, "large");
    EXPECT_EQ(reloaded.layoutPreference, playback::core::ui::LayoutPreference::ForceCompactTouch);
    ASSERT_TRUE(reloaded.simulatedInputMode.has_value());
    EXPECT_EQ(*reloaded.simulatedInputMode, InputMode::Touch);
    EXPECT_TRUE(reloaded.compactTimelineExpanded);
    EXPECT_TRUE(reloaded.shortcutKeyframeLensFreeCamera);
    EXPECT_NEAR(reloaded.trackListWidthRatio, 0.24f, 1e-4f);
    ASSERT_TRUE(reloaded.timelineViews.contains("replay_a.playback"));
    EXPECT_NEAR(reloaded.timelineViews.at("replay_a.playback").zoomScale, 3.5f, 1e-4f);
    EXPECT_NEAR(reloaded.timelineViews.at("replay_a.playback").horizontalScroll, 42.0f, 1e-4f);
    ASSERT_TRUE(reloaded.hudVisibility.contains("chat"));
    EXPECT_FALSE(reloaded.hudVisibility.at("chat"));
    ASSERT_TRUE(reloaded.previewAudio.has_value());
    EXPECT_TRUE(reloaded.previewAudio->muted);
    EXPECT_NEAR(reloaded.previewAudio->volume, 0.45f, 1e-4f);
    EXPECT_FALSE(reloaded.previewAudio->silentWhilePaused);

    port.saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(store.saveRecordingIndicatorCalls, 1);
    EXPECT_EQ(port.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(store.loadRecordingIndicatorCalls, 1);

    ReplayPreferences replayPrefs;
    replayPrefs.disableServerResourcePacks = true;
    replayPrefs.ignoredCustomPackets       = {"custom.alpha", "custom.beta"};
    port.saveReplayPreferences(replayPrefs);
    EXPECT_EQ(store.saveReplayPreferencesCalls, 1);
    auto const loadedReplay = port.loadReplayPreferences();
    EXPECT_EQ(store.loadReplayPreferencesCalls, 1);
    EXPECT_TRUE(loadedReplay.disableServerResourcePacks);
    ASSERT_EQ(loadedReplay.ignoredCustomPackets.size(), 2u);
    EXPECT_EQ(loadedReplay.ignoredCustomPackets[0], "custom.alpha");
    EXPECT_EQ(loadedReplay.ignoredCustomPackets[1], "custom.beta");
}

TEST(PreferencesStoreContractTest, PartialSaveNonClobberingAndZeroGlobalSideEffects) {
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost(host);
    host.config().replay.disableServerResourcePacks = false;
    host.config().replay.ignoredCustomPackets       = {"sentinel.packet"};

    FakePreferencesStore store;
    IPreferencesStore&   port = store;

    ReplayPreferences replayPrefs;
    replayPrefs.disableServerResourcePacks = true;
    replayPrefs.ignoredCustomPackets       = {"custom.one", "custom.two"};
    port.saveReplayPreferences(replayPrefs);
    port.saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition::TopLeft);

    // Saving layout must not clobber replay prefs or recording indicator.
    EditorLayoutPreferences layout;
    layout.detailsWidthRatio     = 0.29f;
    layout.hudVisibility["chat"] = false;
    layout.previewAudio          = PreviewAudioPreferences{true, 0.6f, false};
    port.saveEditorLayout(layout);

    auto const afterLayoutReplay = port.loadReplayPreferences();
    EXPECT_TRUE(afterLayoutReplay.disableServerResourcePacks);
    ASSERT_EQ(afterLayoutReplay.ignoredCustomPackets.size(), 2u);
    EXPECT_EQ(afterLayoutReplay.ignoredCustomPackets[0], "custom.one");
    EXPECT_EQ(port.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);

    // Saving replay prefs must not clobber layout or recording indicator.
    ReplayPreferences updatedReplay;
    updatedReplay.disableServerResourcePacks = false;
    updatedReplay.ignoredCustomPackets       = {"custom.three"};
    port.saveReplayPreferences(updatedReplay);

    auto const afterReplayLayout = port.loadEditorLayout();
    EXPECT_NEAR(afterReplayLayout.detailsWidthRatio, 0.29f, 1e-4f);
    ASSERT_TRUE(afterReplayLayout.hudVisibility.contains("chat"));
    EXPECT_FALSE(afterReplayLayout.hudVisibility.at("chat"));
    ASSERT_TRUE(afterReplayLayout.previewAudio.has_value());
    EXPECT_NEAR(afterReplayLayout.previewAudio->volume, 0.6f, 1e-4f);
    EXPECT_EQ(port.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);

    // Zero global side effects on platformHost().config().
    EXPECT_FALSE(host.config().replay.disableServerResourcePacks);
    ASSERT_EQ(host.config().replay.ignoredCustomPackets.size(), 1u);
    EXPECT_EQ(host.config().replay.ignoredCustomPackets[0], "sentinel.packet");
}

TEST(PreferencesStoreContractTest, GlobalRegistryRoundtrip) {
    auto* const previous = tryPreferencesStore();
    setPreferencesStore(nullptr);
    EXPECT_FALSE(hasPreferencesStore());
    EXPECT_EQ(tryPreferencesStore(), nullptr);

    FakePreferencesStore store;
    setPreferencesStore(&store);
    EXPECT_TRUE(hasPreferencesStore());
    EXPECT_EQ(tryPreferencesStore(), &store);

    setPreferencesStore(previous);
}

TEST(PreferencesStoreContractTest, EditorViewModelMultiComponentPersistenceRoundtrip) {
    FakePreferencesStore store;
    auto                 domain = makeSampleEditorState(300, 0.0);
    auto                 proj   = std::make_shared<playback::state::editing::model::EditorStateExt>(*domain.project);
    proj->projectPath           = "session_replay.playback";
    domain.project              = proj;

    {
        EditorViewModel vm1(&store);
        vm1.initialize();
        vm1.syncDomainState(domain, 0.016f);

        vm1.dispatch(actions::SetDetailsWidthRatio{0.32f, true});
        vm1.dispatch(actions::SetTimelineHeightRatio{0.41f, true});
        vm1.dispatch(actions::SetVideoAspectRatio{2.35f});
        vm1.dispatch(actions::SetCameraPathVisible{false});
        vm1.dispatch(actions::SetInfoOverlayVisible{false});
        vm1.dispatch(actions::SetAutoPreviewEnabled{false});
        vm1.dispatch(
            actions::SetCompositionGuides{
                playback::core::ui::guides::GuideSet{true, false, true}
        }
        );
        vm1.dispatch(actions::SetSnapEnabled{false});
        vm1.dispatch(actions::SetUiScaleTier{playback::core::ui::UiScaleTier::Large});
        vm1.dispatch(actions::SetLayoutPreference{playback::core::ui::LayoutPreference::ForceCompactTouch});
        vm1.dispatch(actions::SetSimulatedInputMode{InputMode::Touch});
        vm1.dispatch(actions::SetCompactTimelineExpanded{true});
        vm1.dispatch(actions::SetShortcutKeyframeLensMode{ShortcutKeyframeLensMode::FreeCamera});
        vm1.dispatch(actions::SetTimelineViewMetrics{0.25f, 2.75f, 135.0f, true});
        vm1.savePreferences();
    }

    EXPECT_GT(store.saveEditorLayoutCalls, 0);

    {
        EditorViewModel vm2(&store);
        vm2.initialize();
        vm2.syncDomainState(domain, 0.016f);

        auto const& state = vm2.uiState();
        EXPECT_NEAR(state.detailsWidthRatio, 0.32f, 1e-4f);
        EXPECT_NEAR(state.timelineHeightRatio, 0.41f, 1e-4f);
        EXPECT_NEAR(state.videoAspectRatio, 2.35f, 1e-4f);
        EXPECT_FALSE(state.cameraPathVisible);
        EXPECT_FALSE(state.infoOverlayVisible);
        EXPECT_FALSE(state.autoPreviewEnabled);
        EXPECT_TRUE(state.compositionGuides.thirds);
        EXPECT_FALSE(state.compositionGuides.centre);
        EXPECT_TRUE(state.compositionGuides.safe);
        EXPECT_FALSE(state.snapEnabled);
        EXPECT_EQ(state.uiScaleTier, playback::core::ui::UiScaleTier::Large);
        EXPECT_EQ(state.layoutPreference, playback::core::ui::LayoutPreference::ForceCompactTouch);
        ASSERT_TRUE(state.simulatedInputMode.has_value());
        EXPECT_EQ(*state.simulatedInputMode, InputMode::Touch);
        EXPECT_TRUE(state.compactTimelineExpanded);
        EXPECT_EQ(state.shortcutKeyframeLensMode, ShortcutKeyframeLensMode::FreeCamera);
        EXPECT_NEAR(state.trackListWidthRatio, 0.25f, 1e-4f);
        EXPECT_NEAR(state.timelineZoomScale, 2.75f, 1e-4f);
        EXPECT_NEAR(state.timelineHorizontalScroll, 135.0f, 1e-4f);
    }
}

TEST(PreferencesStoreContractTest, EditorViewModelHudPreviewAudioAndIndicatorCallbacks) {
    FakePreferencesStore store;
    store.editorLayout.hudVisibility["chat"]       = false;
    store.editorLayout.hudVisibility["scoreboard"] = false;
    store.editorLayout.previewAudio                = PreviewAudioPreferences{true, 0.35f, false};

    std::array<bool, playback::visuals::HudElementCount> runtimeHud{};
    runtimeHud.fill(true);
    bool                                                               runtimeMuted             = false;
    float                                                              runtimeVolume            = 1.0f;
    bool                                                               runtimeSilentWhilePaused = true;
    std::optional<playback::configuration::RecordingIndicatorPosition> observedIndicator;

    EditorViewModel                   vm(&store);
    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onHudElementShownChanged = [&](playback::visuals::HudElement elem, bool shown) {
        runtimeHud[static_cast<std::size_t>(elem)] = shown;
    };
    callbacks.queryHudElementShown = [&](playback::visuals::HudElement elem) {
        return runtimeHud[static_cast<std::size_t>(elem)];
    };
    callbacks.onPreviewAudioMutedChanged             = [&](bool muted) { runtimeMuted = muted; };
    callbacks.onPreviewAudioVolumeChanged            = [&](float vol) { runtimeVolume = vol; };
    callbacks.onPreviewAudioSilentWhilePausedChanged = [&](bool silent) { runtimeSilentWhilePaused = silent; };
    callbacks.queryPreviewAudioMuted                 = [&]() { return runtimeMuted; };
    callbacks.queryPreviewAudioVolume                = [&]() { return runtimeVolume; };
    callbacks.queryPreviewAudioSilentWhilePaused     = [&]() { return runtimeSilentWhilePaused; };
    callbacks.onRecordingIndicatorChanged            = [&](playback::configuration::RecordingIndicatorPosition pos) {
        observedIndicator = pos;
    };
    vm.setRuntimeCallbacks(std::move(callbacks));

    vm.initialize();
    EXPECT_FALSE(runtimeHud[static_cast<std::size_t>(playback::visuals::HudElement::Chat)]);
    EXPECT_FALSE(runtimeHud[static_cast<std::size_t>(playback::visuals::HudElement::Scoreboard)]);
    EXPECT_TRUE(runtimeHud[static_cast<std::size_t>(playback::visuals::HudElement::Hotbar)]);
    EXPECT_TRUE(runtimeMuted);
    EXPECT_NEAR(runtimeVolume, 0.35f, 1e-4f);
    EXPECT_FALSE(runtimeSilentWhilePaused);

    runtimeHud[static_cast<std::size_t>(playback::visuals::HudElement::Chat)] = true;
    runtimeMuted                                                              = false;
    runtimeVolume                                                             = 0.8f;
    runtimeSilentWhilePaused                                                  = true;
    vm.savePreferences();

    ASSERT_TRUE(store.editorLayout.hudVisibility.contains("chat"));
    EXPECT_TRUE(store.editorLayout.hudVisibility.at("chat"));
    ASSERT_TRUE(store.editorLayout.previewAudio.has_value());
    EXPECT_FALSE(store.editorLayout.previewAudio->muted);
    EXPECT_NEAR(store.editorLayout.previewAudio->volume, 0.8f, 1e-4f);
    EXPECT_TRUE(store.editorLayout.previewAudio->silentWhilePaused);

    vm.setRecordingIndicatorPosition(playback::configuration::RecordingIndicatorPosition::Hidden);
    ASSERT_TRUE(observedIndicator.has_value());
    EXPECT_EQ(*observedIndicator, playback::configuration::RecordingIndicatorPosition::Hidden);
    EXPECT_EQ(store.recordingIndicator, playback::configuration::RecordingIndicatorPosition::Hidden);
    EXPECT_EQ(store.saveRecordingIndicatorCalls, 1);
}

} // namespace
} // namespace playback::ports
