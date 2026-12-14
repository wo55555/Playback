#include "playback/ports/IPreferencesStore.h"

#include <cmath>
#include <memory>
#include <string>

#include "playback/state/editor/EditorUiAction.h"
#include "playback/state/editor/EditorViewModel.h"

#include "testing/builders/test_data_builders.h"
#include "testing/fakes/fake_preferences_store.h"
#include "testing/test_framework.h"

namespace playback::ports {
namespace {

using EditorViewModel          = playback::state::editor::EditorViewModel;
using ShortcutKeyframeLensMode = playback::state::editor::ShortcutKeyframeLensMode;
namespace actions              = playback::state::editor::actions;
using playback::testing::builders::makeSampleEditorState;
using playback::testing::fakes::FakePreferencesStore;

TEST(PreferencesStoreContractTest, StoreLoadSaveAndHooksContract) {
    FakePreferencesStore store;
    IPreferencesStore&   port = store;

    auto const defaults = port.loadEditorLayout();
    EXPECT_NEAR(defaults.detailsWidthRatio, 0.215f, 1e-4f);
    EXPECT_NEAR(defaults.timelineHeightRatio, 0.281f, 1e-4f);
    EXPECT_TRUE(defaults.cameraPathVisible);
    EXPECT_FALSE(defaults.infoOverlayVisible);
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

    port.saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(store.saveRecordingIndicatorCalls, 1);
    EXPECT_EQ(port.loadRecordingIndicator(), playback::configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_EQ(store.loadRecordingIndicatorCalls, 1);

    port.loadIgnoredCustomPackets();
    EXPECT_EQ(store.loadIgnoredCustomPacketsCalls, 1);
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

} // namespace
} // namespace playback::ports
