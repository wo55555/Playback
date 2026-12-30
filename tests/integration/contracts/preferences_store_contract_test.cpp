#include "playback/configuration/PreferencesStore.h"

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "playback/state/EditorLayoutStore.h"
#include "playback/state/editor/EditorUiAction.h"
#include "playback/state/editor/EditorViewModel.h"

#include <filesystem>
#include <fstream>
#include <iterator>

#include "fakes/FakeGame.h"
#include "testing/builders/test_data_builders.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::configuration {
namespace {

using core::ui::InputMode;
using EditorViewModel          = playback::state::editor::EditorViewModel;
using ShortcutKeyframeLensMode = playback::state::editor::ShortcutKeyframeLensMode;
namespace actions              = playback::state::editor::actions;
using playback::testing::builders::makeSampleEditorState;

TEST(PreferencesStoreContractTest, StoreLoadSaveRoundTrip) {
    game::fake::ScopedFakeContext ctx;
    PreferencesStore              store(*ctx);

    auto const defaults = store.loadEditorLayout();
    EXPECT_NEAR(defaults.detailsWidthRatio, 0.215f, 1e-4f);
    EXPECT_NEAR(defaults.timelineHeightRatio, 0.281f, 1e-4f);
    EXPECT_TRUE(defaults.cameraPathVisible);
    EXPECT_FALSE(defaults.infoOverlayVisible);
    EXPECT_TRUE(defaults.hudVisibility.empty());
    EXPECT_FALSE(defaults.previewAudio.has_value());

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
    store.saveEditorLayout(updated);

    auto const reloaded = store.loadEditorLayout();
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

    store.saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(store.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);

    ReplayPreferences replayPrefs;
    replayPrefs.disableServerResourcePacks = true;
    replayPrefs.ignoredCustomPackets       = {"custom.alpha", "custom.beta"};
    store.saveReplayPreferences(replayPrefs);
    auto const loadedReplay = store.loadReplayPreferences();
    EXPECT_TRUE(loadedReplay.disableServerResourcePacks);
    ASSERT_EQ(loadedReplay.ignoredCustomPackets.size(), 2u);
    EXPECT_EQ(loadedReplay.ignoredCustomPackets[0], "custom.alpha");
    EXPECT_EQ(loadedReplay.ignoredCustomPackets[1], "custom.beta");
}

TEST(PreferencesStoreContractTest, PartialSaveNonClobberingAndZeroGlobalSideEffects) {
    game::fake::ScopedFakeContext ctx;
    PreferencesStore              store(*ctx);
    ASSERT_TRUE(game::isOk(game::system::writePreference(ctx, game::PreferenceFile::Config, "sentinel")));

    ReplayPreferences replayPrefs;
    replayPrefs.disableServerResourcePacks = true;
    replayPrefs.ignoredCustomPackets       = {"custom.one", "custom.two"};
    store.saveReplayPreferences(replayPrefs);
    store.saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition::TopLeft);

    // Saving layout must not clobber replay prefs or recording indicator.
    EditorLayoutPreferences layout;
    layout.detailsWidthRatio     = 0.29f;
    layout.hudVisibility["chat"] = false;
    layout.previewAudio          = PreviewAudioPreferences{true, 0.6f, false};
    store.saveEditorLayout(layout);

    auto const afterLayoutReplay = store.loadReplayPreferences();
    EXPECT_TRUE(afterLayoutReplay.disableServerResourcePacks);
    ASSERT_EQ(afterLayoutReplay.ignoredCustomPackets.size(), 2u);
    EXPECT_EQ(afterLayoutReplay.ignoredCustomPackets[0], "custom.one");
    EXPECT_EQ(store.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);

    // Saving replay prefs must not clobber layout or recording indicator.
    ReplayPreferences updatedReplay;
    updatedReplay.disableServerResourcePacks = false;
    updatedReplay.ignoredCustomPackets       = {"custom.three"};
    store.saveReplayPreferences(updatedReplay);

    auto const afterReplayLayout = store.loadEditorLayout();
    EXPECT_NEAR(afterReplayLayout.detailsWidthRatio, 0.29f, 1e-4f);
    ASSERT_TRUE(afterReplayLayout.hudVisibility.contains("chat"));
    EXPECT_FALSE(afterReplayLayout.hudVisibility.at("chat"));
    ASSERT_TRUE(afterReplayLayout.previewAudio.has_value());
    EXPECT_NEAR(afterReplayLayout.previewAudio->volume, 0.6f, 1e-4f);
    EXPECT_EQ(store.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);

    auto const config = game::system::readPreference(ctx, game::PreferenceFile::Config);
    ASSERT_TRUE(game::isOk(config));
    EXPECT_EQ(std::get<0>(config), "sentinel");
}

TEST(PreferencesStoreContractTest, FailedReadPreservesExistingLayout) {
    game::fake::ScopedFakeContext ctx;
    PreferencesStore              store(*ctx);
    EditorLayoutPreferences       layout;
    layout.detailsWidthRatio = 0.33f;
    store.saveEditorLayout(layout);
    game::fake::failNextCall(ctx, "readPreference");
    store.saveEditorLayout({});
    EXPECT_FLOAT_EQ(store.loadEditorLayout().detailsWidthRatio, 0.33f);
}

TEST(PreferencesStoreContractTest, EditorViewModelMultiComponentPersistenceRoundtrip) {
    game::fake::ScopedFakeContext ctx;
    PreferencesStore              store(*ctx);
    auto                          domain = makeSampleEditorState(300, 0.0);
    auto proj         = std::make_shared<playback::state::editing::model::EditorStateExt>(*domain.project);
    proj->projectPath = "session_replay.playback";
    domain.project    = proj;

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
    game::fake::ScopedFakeContext ctx;
    PreferencesStore              store(*ctx);
    EditorLayoutPreferences       layout;
    layout.hudVisibility["chat"]       = false;
    layout.hudVisibility["scoreboard"] = false;
    layout.previewAudio                = PreviewAudioPreferences{true, 0.35f, false};

    store.saveEditorLayout(layout);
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

    layout = store.loadEditorLayout();
    ASSERT_TRUE(layout.hudVisibility.contains("chat"));
    EXPECT_TRUE(layout.hudVisibility.at("chat"));
    ASSERT_TRUE(layout.previewAudio.has_value());
    EXPECT_FALSE(layout.previewAudio->muted);
    EXPECT_NEAR(layout.previewAudio->volume, 0.8f, 1e-4f);
    EXPECT_TRUE(layout.previewAudio->silentWhilePaused);

    vm.setRecordingIndicatorPosition(playback::configuration::RecordingIndicatorPosition::Hidden);
    ASSERT_TRUE(observedIndicator.has_value());
    EXPECT_EQ(*observedIndicator, playback::configuration::RecordingIndicatorPosition::Hidden);
    EXPECT_EQ(store.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::Hidden);
}

TEST(PreferencesStoreContractTest, EditorLayoutFallsBackToLegacyRootAndWritesConfigSubdir) {
    struct StoragePathsRestore {
        game::Context&     ctx;
        game::StoragePaths previous;
        ~StoragePathsRestore() { game::fake::setStoragePaths(ctx, previous); }
    };

    playback::testing::ScopedTempDir temp("editor_layout_legacy_fallback");
    auto const                       modRoot    = temp.path();
    auto const                       configDir  = temp.child("config");
    auto const                       legacyFile = modRoot / "editor-layout.json";
    auto const                       configFile = configDir / "editor-layout.json";

    auto& ctx      = game::activeContext();
    auto  prevRes  = game::system::storagePaths(ctx);
    StoragePathsRestore restore{ctx, game::isOk(prevRes) ? std::get<0>(prevRes) : game::StoragePaths{}};

    game::StoragePaths paths;
    paths.root   = modRoot.string();
    paths.config = configDir.string();
    game::fake::setStoragePaths(ctx, paths);

    std::string const legacyJson = R"({"detailsWidthRatio":0.37,"showCameraPath":false,"legacyMarker":"keep"})";
    {
        std::ofstream out(legacyFile, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << legacyJson;
    }
    ASSERT_TRUE(std::filesystem::exists(legacyFile));
    ASSERT_FALSE(std::filesystem::exists(configFile));

    playback::state::FilePreferencesStore store;
    auto const loaded = store.loadEditorLayout();
    EXPECT_NEAR(loaded.detailsWidthRatio, 0.37f, 1e-4f);
    EXPECT_FALSE(loaded.cameraPathVisible);

    auto updated              = loaded;
    updated.detailsWidthRatio = 0.28f;
    updated.cameraPathVisible = true;
    store.saveEditorLayout(updated);

    EXPECT_TRUE(std::filesystem::exists(configFile));
    auto readText = [](std::filesystem::path const& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    EXPECT_EQ(readText(legacyFile), legacyJson);
    auto const writtenConfig = readText(configFile);
    EXPECT_NE(writtenConfig.find("\"legacyMarker\""), std::string::npos);

    auto const reloaded = store.loadEditorLayout();
    EXPECT_NEAR(reloaded.detailsWidthRatio, 0.28f, 1e-4f);
    EXPECT_TRUE(reloaded.cameraPathVisible);
}

} // namespace
} // namespace playback::configuration
