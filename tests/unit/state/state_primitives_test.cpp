#include "playback/configuration/ConfigStore.h"
#include "playback/utils/StateStore.h"
#include "playback/editor/ui/components/PopupEscape.h"
#include "playback/exporting/ExportSession.h"
#include "playback/state/EditorController.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectSerializer.h"
#include "playback/state/editing/TimelineNavigation.h"
#include "playback/state/editing/models/SceneVisibility.h"
#include "playback/state/editing/models/SelectionModel.h"
#include "playback/state/FeedbackQueue.h"

#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "testing/replay_tick_driver.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using core::util::StateStore;
using editor::ui::widgets::escapeClosesTopPopup;
using editor::ui::widgets::EscapeState;
namespace ClipOps = state::editing::ClipOps;
using state::editing::deserializeProject;
using state::editing::serializeProject;
using state::editing::model::BlockOverrideEntry;
using state::editing::model::BlockOverrideSet;
using state::editing::model::CameraEntity;
using state::editing::model::CameraInterpolationType;
using state::editing::model::CameraKeyframe;
using state::editing::model::Clip;
using state::editing::model::DefaultSkyColor;
using state::editing::model::EditorStateExt;
using state::editing::model::Scene;
using state::editing::model::SceneVisibility;
using state::editing::model::SelectedClipCut;
using state::editing::model::SelectedKeyframe;
using state::editing::model::SelectionModel;
using state::editing::model::SkyMode;
using state::editing::model::TimeOfDayKeyframe;
using state::editing::model::WeatherKeyframe;
using state::editing::model::WeatherOverride;
using state::feedback::FeedbackQueue;
using state::feedback::ToastSeverity;

Clip makeClip(std::string id, int inTick, int outTick, bool exportEnabled = true, bool locked = false) {
    Clip clip;
    clip.id            = std::move(id);
    clip.name          = clip.id;
    clip.inTick        = inTick;
    clip.outTick       = outTick;
    clip.exportEnabled = exportEnabled;
    clip.locked        = locked;
    return clip;
}

EditorStateExt makeProjectState(int totalTicks = 200) {
    EditorStateExt state;
    state.totalTicks = totalTicks;
    CameraEntity cam;
    cam.id   = "cam_1";
    cam.name = "Camera 1";
    state.cameras.push_back(cam);
    ClipOps::ensureDefaultScene(state, "Scene 1", "Clip 1");
    return state;
}

TEST(EditorControllerTest, PausedFreeViewClearsOnStopOrExternalSessionExit) {
    testing::ReplayTestContext env;
    testing::makeReadyReplayWorld(env.ctx);
    core::replay::Replayer   session(env.ctx);
    exporting::ExportSession exports(env.ctx, session);
    state::EditorContext     context(session);
    state::EditorController  editor(context, session, exports);

    for (bool const stopViaEditor : {true, false}) {
        session.enterLiveSession();
        editor.tick(true);
        EXPECT_TRUE(session.isPaused());
        EXPECT_FALSE(context.previewFlags().previewFreeView);
        context.submit({.type = state::EditorActionType::SetFollowRecordedPlayer, .value = true});
        editor.tick(true);
        context.submit({.type = state::EditorActionType::SetFollowRecordedPlayer, .value = false});
        editor.tick(true);
        EXPECT_TRUE(context.previewFlags().previewFreeView);

        if (stopViaEditor) context.submit({state::EditorActionType::StopReplay});
        else session.requestStop();
        editor.tick(false);
        EXPECT_FALSE(session.isActive());
        EXPECT_FALSE(context.snapshot().previewFreeView);
        EXPECT_FALSE(context.previewFlags().previewFreeView);
    }
    editor.reset();
}

TEST(StateStoreTest, NotifiesSubscribersAndIncrementsVersionOnChanges) {
    StateStore<int> store{10};
    EXPECT_EQ(store.value(), 10);
    EXPECT_EQ(store.version(), 0ULL);

    int        notifiedCount = 0;
    int        lastValue     = 0;
    auto const subId         = store.subscribe([&](int const& value) {
        ++notifiedCount;
        lastValue = value;
    });

    store.set(20);
    EXPECT_EQ(store.value(), 20);
    EXPECT_EQ(store.version(), 1ULL);
    EXPECT_EQ(notifiedCount, 1);
    EXPECT_EQ(lastValue, 20);

    // Void-returning update always increments version and notifies.
    store.update([](int& value) { value += 5; });
    EXPECT_EQ(store.value(), 25);
    EXPECT_EQ(store.version(), 2ULL);
    EXPECT_EQ(notifiedCount, 2);
    EXPECT_EQ(lastValue, 25);

    // Bool-returning update suppresses version/notification when returning false.
    store.update([](int&) { return false; });
    EXPECT_EQ(store.value(), 25);
    EXPECT_EQ(store.version(), 2ULL);
    EXPECT_EQ(notifiedCount, 2);

    store.update([](int& value) {
        value = 42;
        return true;
    });
    EXPECT_EQ(store.value(), 42);
    EXPECT_EQ(store.version(), 3ULL);
    EXPECT_EQ(notifiedCount, 3);
    EXPECT_EQ(lastValue, 42);

    store.unsubscribe(subId);
    store.set(99);
    EXPECT_EQ(store.value(), 99);
    EXPECT_EQ(store.version(), 4ULL);
    EXPECT_EQ(notifiedCount, 3);
}

TEST(FeedbackQueueTest, ShowsTicksExpiresAndClearsToasts) {
    FeedbackQueue queue;
    EXPECT_FALSE(queue.state().toast.visible);
    EXPECT_FALSE(queue.state().error.open);
    EXPECT_EQ(queue.store().version(), 0ULL);

    queue.showToast("Saved", 2.0f, ToastSeverity::Success);
    EXPECT_TRUE(queue.state().toast.visible);
    EXPECT_EQ(queue.state().toast.message, "Saved");
    EXPECT_EQ(queue.state().toast.severity, ToastSeverity::Success);
    EXPECT_NEAR(queue.state().toast.elapsedSec, 0.0f, 1e-4f);
    EXPECT_NEAR(queue.state().toast.durationSec, 2.0f, 1e-4f);
    EXPECT_EQ(queue.store().version(), 1ULL);

    // Non-positive or non-finite dt is ignored without bumping version.
    queue.tick(0.0f);
    queue.tick(-1.0f);
    queue.tick(std::numeric_limits<float>::quiet_NaN());
    EXPECT_EQ(queue.store().version(), 1ULL);

    queue.tick(1.0f);
    EXPECT_TRUE(queue.state().toast.visible);
    EXPECT_NEAR(queue.state().toast.elapsedSec, 1.0f, 1e-4f);
    EXPECT_EQ(queue.store().version(), 2ULL);

    // Reaching duration clears the toast.
    queue.tick(1.0f);
    EXPECT_FALSE(queue.state().toast.visible);
    EXPECT_TRUE(queue.state().toast.message.empty());
    EXPECT_EQ(queue.store().version(), 3ULL);

    // Clearing an empty toast is a no-op.
    queue.clearToast();
    EXPECT_EQ(queue.store().version(), 3ULL);

    queue.showToast("Temp", 5.0f, ToastSeverity::Warning);
    EXPECT_TRUE(queue.state().toast.visible);
    EXPECT_EQ(queue.store().version(), 4ULL);
    queue.clearToast();
    EXPECT_FALSE(queue.state().toast.visible);
    EXPECT_EQ(queue.store().version(), 5ULL);
}

TEST(FeedbackQueueTest, ShowsAndDismissesErrorsWithNoOpGuard) {
    FeedbackQueue queue;
    queue.dismissError();
    EXPECT_EQ(queue.store().version(), 0ULL);

    queue.showError("Export Failed", "Disk full");
    EXPECT_TRUE(queue.state().error.open);
    EXPECT_EQ(queue.state().error.title, "Export Failed");
    EXPECT_EQ(queue.state().error.message, "Disk full");
    EXPECT_EQ(queue.store().version(), 1ULL);

    queue.dismissError();
    EXPECT_FALSE(queue.state().error.open);
    EXPECT_TRUE(queue.state().error.title.empty());
    EXPECT_TRUE(queue.state().error.message.empty());
    EXPECT_EQ(queue.store().version(), 2ULL);

    queue.dismissError();
    EXPECT_EQ(queue.store().version(), 2ULL);
}

TEST(TimelineNavigationTest, ResolvesSmartEdgeTicksForInteriorAndBoundaryExportPoints) {
    using state::editing::TimelineNavigation::resolveSmartEdgeTick;

    // Empty or non-positive replay length always resolves to 0.
    EXPECT_EQ(resolveSmartEdgeTick(50, 0, 10, 90, false), 0);
    EXPECT_EQ(resolveSmartEdgeTick(50, 0, 10, 90, true), 0);
    EXPECT_EQ(resolveSmartEdgeTick(10, -5, 1, 2, false), 0);

    // Home / SkipStart with interior In point [20, 80] in total=200.
    EXPECT_EQ(resolveSmartEdgeTick(150, 200, 20, 80, false), 20);
    EXPECT_EQ(resolveSmartEdgeTick(21, 200, 20, 80, false), 20);
    EXPECT_EQ(resolveSmartEdgeTick(20, 200, 20, 80, false), 0);
    EXPECT_EQ(resolveSmartEdgeTick(5, 200, 20, 80, false), 0);
    EXPECT_EQ(resolveSmartEdgeTick(0, 200, 20, 80, false), 0);

    // End / SkipEnd with interior Out point [20, 80] in total=200.
    EXPECT_EQ(resolveSmartEdgeTick(0, 200, 20, 80, true), 80);
    EXPECT_EQ(resolveSmartEdgeTick(79, 200, 20, 80, true), 80);
    EXPECT_EQ(resolveSmartEdgeTick(80, 200, 20, 80, true), 200);
    EXPECT_EQ(resolveSmartEdgeTick(150, 200, 20, 80, true), 200);
    EXPECT_EQ(resolveSmartEdgeTick(200, 200, 20, 80, true), 200);

    // Boundary In==0 or Out==total jumps directly to 0 / total.
    EXPECT_EQ(resolveSmartEdgeTick(50, 200, 0, 80, false), 0);
    EXPECT_EQ(resolveSmartEdgeTick(50, 200, 20, 200, true), 200);

    // Single-ended unset In/Out (-1) still stops at the valid interior bound.
    EXPECT_EQ(resolveSmartEdgeTick(100, 200, 30, -1, false), 30);
    EXPECT_EQ(resolveSmartEdgeTick(100, 200, -1, 150, true), 150);

    // Inverted or zero-width range ignores interior stops.
    EXPECT_EQ(resolveSmartEdgeTick(100, 200, 80, 80, false), 0);
    EXPECT_EQ(resolveSmartEdgeTick(100, 200, 90, 80, true), 200);
}

TEST(TimelineNavigationTest, ResolvesExportPointJumpTargets) {
    using state::editing::TimelineNavigation::resolveExportPointTick;

    EXPECT_EQ(resolveExportPointTick(0, 10, 50, false), 0);
    EXPECT_EQ(resolveExportPointTick(0, 10, 50, true), 0);
    EXPECT_EQ(resolveExportPointTick(200, -1, -1, false), 0);
    EXPECT_EQ(resolveExportPointTick(200, -1, -1, true), 200);
    EXPECT_EQ(resolveExportPointTick(200, 25, 175, false), 25);
    EXPECT_EQ(resolveExportPointTick(200, 25, 175, true), 175);
    EXPECT_EQ(resolveExportPointTick(200, 999, 999, false), 200);
    EXPECT_EQ(resolveExportPointTick(200, 999, 999, true), 200);
}

TEST(SelectionModelTest, SelectsAndDeduplicatesClipCuts) {
    SelectionModel sel;

    sel.select(SelectedClipCut{"cam_1", 60, 60});
    EXPECT_TRUE(sel.hasSelection());
    EXPECT_EQ(sel.clipCutCount(), 1u);
    EXPECT_TRUE(sel.isClipCutSelected("cam_1", 60, 60));
    EXPECT_EQ(sel.selectedIds(), (std::vector<std::string>{"cam_1", "60", "60"}));

    // setClipCuts deduplicates and clears keyframes.
    sel.setClipCuts({
        {"cam_1", 60,  60 },
        {"cam_1", 130, 160},
        {"cam_1", 60,  60 },
    });
    EXPECT_EQ(sel.keyframeCount(), 0u);
    EXPECT_EQ(sel.clipCutCount(), 2u);
    ASSERT_NE(sel.getAs<SelectedClipCut>(), nullptr);
    EXPECT_EQ(*sel.getAs<SelectedClipCut>(), (SelectedClipCut{"cam_1", 130, 160}));
}

TEST(SelectionModelTest, ManagesBoxSelectionAndPrimaryFallback) {
    SelectionModel sel;

    // setBoxSelection deduplicates both keyframes and cuts, preferring last keyframe as primary.
    sel.setBoxSelection(
        {
            {"cam_1", 20 },
            {"cam_1", 120},
            {"cam_1", 20 }
    },
        {{"cam_1", 60, 60}, {"cam_1", 130, 160}, {"cam_1", 130, 160}}
    );
    EXPECT_EQ(sel.keyframeCount(), 2u);
    EXPECT_EQ(sel.clipCutCount(), 2u);
    EXPECT_TRUE(sel.isKeyframeSelected("cam_1", 20));
    EXPECT_TRUE(sel.isKeyframeSelected("cam_1", 120));
    EXPECT_TRUE(sel.isClipCutSelected("cam_1", 60, 60));
    EXPECT_TRUE(sel.isClipCutSelected("cam_1", 130, 160));
    ASSERT_NE(sel.getAs<SelectedKeyframe>(), nullptr);
    EXPECT_EQ(sel.getAs<SelectedKeyframe>()->tick, 120);

    // Toggling off all keyframes falls back primary selection to the last cut.
    sel.toggleKeyframe({"cam_1", 20});
    sel.toggleKeyframe({"cam_1", 120});
    EXPECT_EQ(sel.keyframeCount(), 0u);
    EXPECT_EQ(sel.clipCutCount(), 2u);
    EXPECT_TRUE(sel.hasSelection());
    ASSERT_NE(sel.getAs<SelectedClipCut>(), nullptr);
    EXPECT_EQ(*sel.getAs<SelectedClipCut>(), (SelectedClipCut{"cam_1", 130, 160}));

    // Empty box selection clears selection.
    sel.setClipCuts({
        {"cam_1", 0, 200}
    });
    sel.setBoxSelection({}, {});
    EXPECT_FALSE(sel.hasSelection());
}

TEST(SelectionModelTest, PrunesStaleClipCutsAndKeyframes) {
    EditorStateExt state = makeProjectState(200);
    state.activeSceneId  = "scene_1";
    state.cameras[0].keysByTick.emplace(20, CameraKeyframe{});
    state.cameras[0].keysByTick.emplace(120, CameraKeyframe{});
    state.cameras[0].clips = {
        makeClip("clip_1", 0, 60),
        makeClip("clip_2", 60, 130),
        makeClip("clip_3", 160, 200),
    };

    SelectionModel sel;
    sel.setBoxSelection(
        {
            {"cam_1", 20 },
            {"cam_1", 120}
    },
        {{"cam_1", 60, 60}, {"cam_1", 130, 160}}
    );

    // Mixed pruneInvalid removes deleted keyframe and healed seam while preserving valid items.
    state.cameras[0].keysByTick.erase(120);
    state.cameras[0].clips = {makeClip("clip_1", 0, 130), makeClip("clip_3", 160, 200)};
    sel.pruneInvalid(state);
    EXPECT_EQ(sel.keyframeCount(), 1u);
    EXPECT_TRUE(sel.isKeyframeSelected("cam_1", 20));
    EXPECT_EQ(sel.clipCutCount(), 1u);
    EXPECT_TRUE(sel.isClipCutSelected("cam_1", 130, 160));
    EXPECT_FALSE(sel.isClipCutSelected("cam_1", 60, 60));
    ASSERT_NE(sel.getAs<SelectedKeyframe>(), nullptr);
    EXPECT_EQ(sel.getAs<SelectedKeyframe>()->tick, 20);

    // Invalidating all remaining selections clears selection.
    state.cameras[0].keysByTick.erase(20);
    state.cameras[0].clips = {makeClip("clip_1", 0, 200)};
    sel.pruneInvalid(state);
    EXPECT_FALSE(sel.hasSelection());
    EXPECT_EQ(sel.keyframeCount(), 0u);
    EXPECT_EQ(sel.clipCutCount(), 0u);
}

TEST(SelectionModelTest, ManagesTimeOfDayAndWeatherSelectionWithPruning) {
    EditorStateExt state         = makeProjectState(200);
    state.timeOfDayTrack.present = true;
    state.timeOfDayTrack.keysByTick.emplace(10, TimeOfDayKeyframe{1000, CameraInterpolationType::Linear});
    state.timeOfDayTrack.keysByTick.emplace(50, TimeOfDayKeyframe{12000, CameraInterpolationType::EaseOut});
    state.weatherTrack.present = true;
    state.weatherTrack.keysByTick.emplace(10, WeatherKeyframe{WeatherOverride::Clear});
    state.weatherTrack.keysByTick.emplace(50, WeatherKeyframe{WeatherOverride::Rain});

    SelectionModel selection;
    selection.selectTimeOfDayKeyframes({50, 10, 50});
    EXPECT_TRUE(selection.isTimeOfDayKeyframeSelected(10));
    EXPECT_TRUE(selection.isTimeOfDayKeyframeSelected(50));
    EXPECT_EQ(selection.selectedTimeOfDayKeyframes(), (std::vector<int>{10, 50}));

    state.timeOfDayTrack.keysByTick.erase(10);
    selection.pruneInvalid(state);
    EXPECT_FALSE(selection.isTimeOfDayKeyframeSelected(10));
    EXPECT_TRUE(selection.isTimeOfDayKeyframeSelected(50));
    EXPECT_EQ(selection.selectedTimeOfDayKeyframes(), (std::vector<int>{50}));

    state.timeOfDayTrack.keysByTick.erase(50);
    selection.pruneInvalid(state);
    EXPECT_FALSE(selection.hasSelection());

    selection.selectWeatherTrack();
    EXPECT_TRUE(selection.isWeatherTrackSelected());
    EXPECT_EQ(selection.selectedIds(), (std::vector<std::string>{"weather_track"}));

    selection.selectWeatherKeyframes({50, 10, 50});
    EXPECT_TRUE(selection.isWeatherKeyframeSelected(10));
    EXPECT_TRUE(selection.isWeatherKeyframeSelected(50));
    EXPECT_EQ(selection.selectedWeatherKeyframes(), (std::vector<int>{10, 50}));

    state.weatherTrack.keysByTick.erase(10);
    selection.pruneInvalid(state);
    EXPECT_FALSE(selection.isWeatherKeyframeSelected(10));
    EXPECT_EQ(selection.selectedWeatherKeyframes(), (std::vector<int>{50}));

    selection.selectWeatherTrack();
    state.weatherTrack.present = false;
    state.weatherTrack.keysByTick.clear();
    selection.pruneInvalid(state);
    EXPECT_FALSE(selection.hasSelection());
}

TEST(SceneVisibilityTest, SortsDeduplicatesAndNormalizesHiddenEntities) {
    SceneVisibility visibility;
    EXPECT_TRUE(visibility.isDefault());
    EXPECT_TRUE(visibility.setHidden("42", true));
    EXPECT_TRUE(visibility.setHidden("", true));
    EXPECT_TRUE(visibility.setHidden("7", true));
    EXPECT_FALSE(visibility.setHidden("42", true));
    EXPECT_EQ(visibility.hiddenEntities, (std::vector<std::string>{"", "42", "7"}));
    EXPECT_TRUE(visibility.isHidden(""));
    EXPECT_TRUE(visibility.isHidden("42"));
    EXPECT_FALSE(visibility.isHidden("4"));
    EXPECT_FALSE(visibility.isDefault());

    EXPECT_TRUE(visibility.setHidden("42", false));
    EXPECT_FALSE(visibility.setHidden("42", false));
    EXPECT_FALSE(visibility.isHidden("42"));
    EXPECT_EQ(visibility.hiddenEntities, (std::vector<std::string>{"", "7"}));

    SceneVisibility messy;
    messy.hiddenEntities = {"b", "a", "b", "c", "a"};
    messy.normalize();
    EXPECT_EQ(messy.hiddenEntities, (std::vector<std::string>{"a", "b", "c"}));
}

TEST(ProjectSerializerTest, OmitsDefaultWeatherTrackAndRoundTripsScenesAndVisibility) {
    EditorStateExt project = makeProjectState(300);
    project.projectName    = "serializer-test";

    // Default hidden weatherTrack is omitted from serialized JSON.
    EXPECT_EQ(serializeProject(project).find("\"weatherTrack\""), std::string::npos);

    project.visibility.setHidden("uuid-a", true);
    project.visibility.setHidden("", true);
    project.visibility.hideParticles = true;
    project.visibility.hideXpOrbs    = true;
    ClipOps::syncActiveSceneFromWorking(project);

    Scene scene2;
    scene2.id   = "scene_2";
    scene2.name = "Scene 2";
    scene2.visibility.setHidden("-12345", true);
    scene2.visibility.hideHostileMobs   = true;
    scene2.visibility.hideOtherEntities = true;
    project.scenes.push_back(scene2);

    Scene scene3;
    scene3.id   = "scene_3";
    scene3.name = "Scene 3";
    project.scenes.push_back(scene3);

    // Even unsynced working-copy edits on the active scene must persist during serialization.
    project.visibility.hidePlayers = true;

    std::string const jsonText = serializeProject(project);
    EditorStateExt    loaded;
    std::string       error;
    ASSERT_TRUE(deserializeProject(jsonText, loaded, error));
    EXPECT_TRUE(error.empty());
    ASSERT_EQ(loaded.scenes.size(), 3u);
    EXPECT_EQ(loaded.visibility, project.visibility);
    EXPECT_EQ(loaded.scenes[0].visibility, project.visibility);
    EXPECT_EQ(loaded.scenes[1].visibility, scene2.visibility);
    EXPECT_TRUE(loaded.scenes[2].visibility.isDefault());
}

TEST(ProjectSerializerTest, RoundTripsTimeOfDayTrackAndDaytimeOverride) {
    EditorStateExt project = makeProjectState(300);
    project.projectName    = "serializer-test";

    project.timeOfDayTrack.present = true;
    project.timeOfDayTrack.enabled = false;
    project.timeOfDayTrack.locked  = true;
    TimeOfDayKeyframe todKey;
    todKey.timeOfDay         = 0;
    todKey.interpolationType = CameraInterpolationType::CubicBezier;
    todKey.bezierCtrl1       = {0.25f, 0.1f};
    todKey.bezierCtrl2       = {0.75f, 0.9f};
    project.timeOfDayTrack.keysByTick.emplace(0, todKey);
    project.timeOfDayTrack.keysByTick.emplace(150, TimeOfDayKeyframe{48000, CameraInterpolationType::Smooth});
    project.daytimeOverrideEnabled = true;
    project.daytimeOverrideTicks   = 12000;
    ClipOps::syncActiveSceneFromWorking(project);

    Scene scene2;
    scene2.id                     = "scene_2";
    scene2.name                   = "Scene 2";
    scene2.daytimeOverrideEnabled = true;
    scene2.daytimeOverrideTicks   = 18000;
    project.scenes.push_back(scene2);

    std::string const jsonText = serializeProject(project);
    EditorStateExt    loaded;
    std::string       error;
    ASSERT_TRUE(deserializeProject(jsonText, loaded, error));
    EXPECT_TRUE(error.empty());
    ASSERT_EQ(loaded.scenes.size(), 2u);

    EXPECT_TRUE(loaded.timeOfDayTrack.present);
    EXPECT_FALSE(loaded.timeOfDayTrack.enabled);
    EXPECT_TRUE(loaded.timeOfDayTrack.locked);
    EXPECT_EQ(loaded.timeOfDayTrack.keysByTick.size(), 2u);
    EXPECT_EQ(loaded.timeOfDayTrack.keysByTick.at(0).interpolationType, CameraInterpolationType::CubicBezier);
    EXPECT_NEAR(loaded.timeOfDayTrack.keysByTick.at(0).bezierCtrl1.x, 0.25f, 1e-5f);
    EXPECT_EQ(loaded.timeOfDayTrack.keysByTick.at(150).timeOfDay, 48000);
    EXPECT_TRUE(loaded.daytimeOverrideEnabled);
    EXPECT_EQ(loaded.daytimeOverrideTicks, 12000);

    EXPECT_TRUE(loaded.scenes[1].daytimeOverrideEnabled);
    EXPECT_EQ(loaded.scenes[1].daytimeOverrideTicks, 18000);
}

TEST(ProjectSerializerTest, RoundTripsWeatherTrackOverridesAndSkySettings) {
    EditorStateExt project = makeProjectState(300);
    project.projectName    = "serializer-test";

    project.weatherOverride = WeatherOverride::Overcast;
    project.skyMode         = SkyMode::Solid;
    project.skyColor        = 0xFF00FF;

    project.weatherTrack.present = true;
    project.weatherTrack.enabled = false;
    project.weatherTrack.locked  = true;
    project.weatherTrack.keysByTick.emplace(0, WeatherKeyframe{WeatherOverride::Clear});
    project.weatherTrack.keysByTick.emplace(20, WeatherKeyframe{WeatherOverride::Overcast});
    project.weatherTrack.keysByTick.emplace(40, WeatherKeyframe{WeatherOverride::Rain});
    project.weatherTrack.keysByTick.emplace(60, WeatherKeyframe{WeatherOverride::Snow});
    project.weatherTrack.keysByTick.emplace(80, WeatherKeyframe{WeatherOverride::Thunder});
    project.weatherTrack.keysByTick.emplace(100, WeatherKeyframe{WeatherOverride::Recorded});
    ClipOps::syncActiveSceneFromWorking(project);

    Scene scene2;
    scene2.id                   = "scene_2";
    scene2.name                 = "Scene 2";
    scene2.weatherOverride      = WeatherOverride::Snow;
    scene2.weatherTrack.present = true;
    project.scenes.push_back(scene2);

    std::string const jsonText = serializeProject(project);
    EXPECT_NE(jsonText.find("\"overcast\""), std::string::npos);
    EXPECT_NE(jsonText.find("\"snow\""), std::string::npos);
    EXPECT_NE(jsonText.find("\"weatherTrack\""), std::string::npos);

    EditorStateExt loaded;
    std::string    error;
    ASSERT_TRUE(deserializeProject(jsonText, loaded, error));
    EXPECT_TRUE(error.empty());
    ASSERT_EQ(loaded.scenes.size(), 2u);

    EXPECT_EQ(loaded.weatherOverride, WeatherOverride::Overcast);
    EXPECT_EQ(loaded.skyMode, SkyMode::Solid);
    EXPECT_EQ(loaded.skyColor, 0xFF00FF);

    EXPECT_EQ(loaded.scenes[1].skyMode, SkyMode::Vanilla);
    EXPECT_EQ(loaded.scenes[1].weatherOverride, WeatherOverride::Snow);
    EXPECT_TRUE(loaded.scenes[1].weatherTrack.present);
    EXPECT_TRUE(loaded.scenes[1].weatherTrack.enabled);
    EXPECT_FALSE(loaded.scenes[1].weatherTrack.locked);

    EXPECT_TRUE(loaded.weatherTrack.present);
    EXPECT_FALSE(loaded.weatherTrack.enabled);
    EXPECT_TRUE(loaded.weatherTrack.locked);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.size(), 6u);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(0).weather, WeatherOverride::Clear);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(20).weather, WeatherOverride::Overcast);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(40).weather, WeatherOverride::Rain);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(60).weather, WeatherOverride::Snow);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(80).weather, WeatherOverride::Thunder);
    EXPECT_EQ(loaded.weatherTrack.keysByTick.at(100).weather, WeatherOverride::Recorded);
}

TEST(ProjectSerializerTest, ToleratesInvalidOptionalFieldsAndRejectsUnsupportedVersions) {
    std::string const payload = R"({
        "formatVersion": 1,
        "totalTicks": 100,
        "activeSceneId": "scene_1",
        "scenes": [
            { "id": "scene_1", "name": "Scene 1" },
            { "id": "scene_2", "name": "Scene 2", "visibility": "bogus" },
            { "id": "scene_3", "name": "Scene 3", "visibility": {
                "hiddenEntities": ["z", 5, "a", null, "z"],
                "hidePlayers": "yes",
                "hideParticles": true
            } }
        ]
    })";

    EditorStateExt loaded;
    std::string    error;
    ASSERT_TRUE(deserializeProject(payload, loaded, error));
    ASSERT_EQ(loaded.scenes.size(), 3u);
    EXPECT_TRUE(loaded.visibility.isDefault());
    EXPECT_TRUE(loaded.scenes[0].visibility.isDefault());
    EXPECT_TRUE(loaded.scenes[1].visibility.isDefault());
    EXPECT_EQ(loaded.scenes[2].visibility.hiddenEntities, (std::vector<std::string>{"a", "z"}));
    EXPECT_FALSE(loaded.scenes[2].visibility.hidePlayers);
    EXPECT_TRUE(loaded.scenes[2].visibility.hideParticles);

    std::string const unsupportedPayload = R"({
        "formatVersion": 99,
        "totalTicks": 100,
        "daytimeOverrideEnabled": true,
        "daytimeOverrideTicks": 13000,
        "weatherOverride": "thunder",
        "weatherTrack": {
            "present": true,
            "enabled": true,
            "locked": false,
            "keys": [ { "tick": 15, "weather": "rain" } ]
        }
    })";
    EditorStateExt    unsupportedLoaded;
    error.clear();
    EXPECT_FALSE(deserializeProject(unsupportedPayload, unsupportedLoaded, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(unsupportedLoaded.skyMode, SkyMode::Vanilla);
    EXPECT_EQ(unsupportedLoaded.skyColor, DefaultSkyColor);
}

TEST(BlockOverrideSetTest, NormalizesSetsFindsAndRemovesByCoordinatesAndLayer) {
    BlockOverrideSet overrides;
    EXPECT_TRUE(overrides.isDefault());
    EXPECT_EQ(overrides.find(0, 1, 2, 3), nullptr);
    EXPECT_FALSE(overrides.remove(0, 1, 2, 3));

    overrides.set({0, 10, 64, -5, 0, "minecraft:stone", std::nullopt});
    overrides.set({0, 10, 64, -5, 1, "minecraft:water", 123u});
    overrides.set({-1, 0, 70, 0, 0, "minecraft:netherrack", 456u});
    EXPECT_FALSE(overrides.isDefault());
    ASSERT_EQ(overrides.entries.size(), 3u);
    EXPECT_EQ(overrides.entries[0].dim, -1);
    EXPECT_EQ(overrides.entries[1].layer, 0u);
    EXPECT_EQ(overrides.entries[2].layer, 1u);

    // Overwrite existing key (dim, x, y, z, layer).
    overrides.set({0, 10, 64, -5, 0, "minecraft:glass", 999u});
    ASSERT_EQ(overrides.entries.size(), 3u);
    auto const* found0 = overrides.find(0, 10, 64, -5);
    ASSERT_NE(found0, nullptr);
    EXPECT_EQ(found0->canonical, "minecraft:glass");
    EXPECT_EQ(found0->runtimeId, 999u);
    auto const* found1 = overrides.find(0, 10, 64, -5, 1);
    ASSERT_NE(found1, nullptr);
    EXPECT_EQ(found1->canonical, "minecraft:water");

    EXPECT_TRUE(overrides.remove(0, 10, 64, -5));
    EXPECT_FALSE(overrides.remove(0, 10, 64, -5));
    EXPECT_EQ(overrides.find(0, 10, 64, -5), nullptr);
    EXPECT_NE(overrides.find(0, 10, 64, -5, 1), nullptr);

    overrides.clear();
    EXPECT_TRUE(overrides.isDefault());

    // normalize() sorts by (dim, x, y, z, layer) and keeps the last duplicate.
    BlockOverrideSet messy;
    messy.entries = {
        {1,  0,  0, 0, 0, "minecraft:end_stone", std::nullopt},
        {0,  2, 64, 3, 0, "minecraft:dirt",      1u          },
        {0,  1, 64, 3, 0, "minecraft:oak_log",   2u          },
        {0,  2, 64, 3, 0, "minecraft:diamond",   3u          },
        {0,  2, 64, 3, 1, "minecraft:water",     std::nullopt},
    };
    messy.normalize();
    ASSERT_EQ(messy.entries.size(), 4u);
    EXPECT_EQ(messy.entries[0].canonical, "minecraft:oak_log");
    EXPECT_EQ(messy.entries[1].canonical, "minecraft:diamond");
    EXPECT_EQ(messy.entries[1].runtimeId, 3u);
    EXPECT_EQ(messy.entries[2].layer, 1u);
    EXPECT_EQ(messy.entries[3].dim, 1);
}

TEST(ProjectSerializerTest, RoundTripsBlockOverridesOmitsWhenEmptyAndLoadsLegacyPayload) {
    EditorStateExt project = makeProjectState(300);
    project.projectName    = "block-override-test";

    // Default empty blockOverrides is omitted from serialized JSON.
    EXPECT_EQ(serializeProject(project).find("\"blockOverrides\""), std::string::npos);

    project.blockOverrides.set({0, 12, 65, -8, 0, "minecraft:stone_bricks", std::nullopt});
    project.blockOverrides.set({0, 12, 65, -8, 1, "minecraft:water", 0x80000001u});

    Scene scene2;
    scene2.id   = "scene_2";
    scene2.name = "Scene 2";
    scene2.blockOverrides.set({-1, 4, 32, 9, 0, "minecraft:basalt", 77u});
    project.scenes.push_back(scene2);

    Scene scene3;
    scene3.id   = "scene_3";
    scene3.name = "Scene 3";
    project.scenes.push_back(scene3);

    std::string const jsonText = serializeProject(project);
    EXPECT_NE(jsonText.find("\"blockOverrides\""), std::string::npos);

    EditorStateExt loaded;
    std::string    error;
    ASSERT_TRUE(deserializeProject(jsonText, loaded, error));
    EXPECT_TRUE(error.empty());
    ASSERT_EQ(loaded.scenes.size(), 3u);
    EXPECT_EQ(loaded.blockOverrides, project.blockOverrides);
    EXPECT_EQ(loaded.scenes[0].blockOverrides, project.blockOverrides);
    EXPECT_EQ(loaded.scenes[1].blockOverrides, scene2.blockOverrides);
    EXPECT_TRUE(loaded.scenes[2].blockOverrides.isDefault());

    auto const* withRuntimeId = loaded.blockOverrides.find(0, 12, 65, -8, 1);
    ASSERT_NE(withRuntimeId, nullptr);
    EXPECT_EQ(withRuntimeId->runtimeId, 0x80000001u);
    auto const* withoutRuntimeId = loaded.blockOverrides.find(0, 12, 65, -8, 0);
    ASSERT_NE(withoutRuntimeId, nullptr);
    EXPECT_FALSE(withoutRuntimeId->runtimeId.has_value());

    // Backwards-compatible load when "blockOverrides" is absent or omits optional fields.
    std::string const legacyPayload = R"({
        "formatVersion": 1,
        "totalTicks": 100,
        "activeSceneId": "scene_1",
        "scenes": [
            { "id": "scene_1", "name": "Legacy Scene" },
            { "id": "scene_2", "name": "Partial Entries", "blockOverrides": [
                "bad",
                { "dim": 0, "x": 1, "y": 2, "z": 3, "canonical": "minecraft:air" },
                { "dim": 0, "x": 1, "y": 2, "z": 3, "canonical": "minecraft:gold_block", "runtimeId": 55 },
                { "dim": 0, "x": 4, "y": 5, "z": 6, "layer": 2, "canonical": "minecraft:ice", "runtimeId": -1 }
            ] }
        ]
    })";

    EditorStateExt legacyLoaded;
    error.clear();
    ASSERT_TRUE(deserializeProject(legacyPayload, legacyLoaded, error));
    ASSERT_EQ(legacyLoaded.scenes.size(), 2u);
    EXPECT_TRUE(legacyLoaded.blockOverrides.isDefault());
    EXPECT_TRUE(legacyLoaded.scenes[0].blockOverrides.isDefault());
    ASSERT_EQ(legacyLoaded.scenes[1].blockOverrides.entries.size(), 2u);
    auto const* deduped = legacyLoaded.scenes[1].blockOverrides.find(0, 1, 2, 3);
    ASSERT_NE(deduped, nullptr);
    EXPECT_EQ(deduped->layer, 0u);
    EXPECT_EQ(deduped->canonical, "minecraft:gold_block");
    EXPECT_EQ(deduped->runtimeId, 55u);
    auto const* negRuntime = legacyLoaded.scenes[1].blockOverrides.find(0, 4, 5, 6, 2);
    ASSERT_NE(negRuntime, nullptr);
    EXPECT_FALSE(negRuntime->runtimeId.has_value());
}

TEST(PopupEscapeTest, ClosesOnlyKnownNonModalTopPopupOutsideTextInput) {
    EXPECT_TRUE(escapeClosesTopPopup(EscapeState{true, false, 1, true, false}));
    EXPECT_TRUE(escapeClosesTopPopup(EscapeState{true, false, 3, true, false}));
    EXPECT_FALSE(escapeClosesTopPopup(EscapeState{false, false, 1, true, false}));
    EXPECT_FALSE(escapeClosesTopPopup(EscapeState{true, true, 1, true, false}));
    EXPECT_FALSE(escapeClosesTopPopup(EscapeState{true, false, 0, false, false}));
    EXPECT_FALSE(escapeClosesTopPopup(EscapeState{true, false, 1, false, false}));
    EXPECT_FALSE(escapeClosesTopPopup(EscapeState{true, false, 2, true, true}));
}

TEST(ConfigStoreTest, SerializesAndParsesConfigJsonWithClampingAndDefaults) {
    configuration::Config initial;
    initial.version                            = 2;
    initial.locale                             = "en_US";
    initial.command.record.enabled             = false;
    initial.command.record.command             = "rec";
    initial.record.embedServerPacks            = false;
    initial.record.localPlayerUpdatesPerSecond = 80;
    initial.record.indicatorPosition           = configuration::RecordingIndicatorPosition::TopLeft;
    initial.replay.disableServerResourcePacks  = true;
    initial.replay.ignoredCustomPackets        = {"pkt:a", "pkt:b"};

    std::string const     json = configuration::serializeConfigJson(initial);
    configuration::Config parsed;
    ASSERT_TRUE(configuration::parseConfigJson(json, parsed));
    EXPECT_EQ(parsed.version, 2);
    EXPECT_EQ(parsed.locale, "en_US");
    EXPECT_FALSE(parsed.command.record.enabled);
    EXPECT_EQ(parsed.command.record.command, "rec");
    EXPECT_FALSE(parsed.record.embedServerPacks);
    EXPECT_EQ(parsed.record.localPlayerUpdatesPerSecond, 80);
    EXPECT_EQ(parsed.record.indicatorPosition, configuration::RecordingIndicatorPosition::TopLeft);
    EXPECT_TRUE(parsed.replay.disableServerResourcePacks);
    ASSERT_EQ(parsed.replay.ignoredCustomPackets.size(), static_cast<size_t>(2));
    EXPECT_EQ(parsed.replay.ignoredCustomPackets[0], "pkt:a");
    EXPECT_EQ(parsed.replay.ignoredCustomPackets[1], "pkt:b");

    // Out-of-range rates clamp to [20, 120] in steps of 20; empty locale is ignored; unknown indicator defaults to
    // TopRight.
    configuration::Config clamped;
    clamped.locale = "ja_JP";
    ASSERT_TRUE(
        configuration::parseConfigJson(
            R"({"locale":"","record":{"localPlayerUpdatesPerSecond":5,"indicatorPosition":"unknown_pos"}})",
            clamped
        )
    );
    EXPECT_EQ(clamped.locale, "ja_JP");
    EXPECT_EQ(clamped.record.localPlayerUpdatesPerSecond, 20);
    EXPECT_EQ(clamped.record.indicatorPosition, configuration::RecordingIndicatorPosition::TopRight);

    ASSERT_TRUE(configuration::parseConfigJson(R"({"record":{"localPlayerUpdatesPerSecond":200}})", clamped));
    EXPECT_EQ(clamped.record.localPlayerUpdatesPerSecond, 120);

    ASSERT_TRUE(configuration::parseConfigJson(R"({"record":{"localPlayerUpdatesPerSecond":45}})", clamped));
    EXPECT_EQ(clamped.record.localPlayerUpdatesPerSecond, 40);

    // Non-object or invalid JSON returns false without mutating outConfig.
    configuration::Config untouched;
    untouched.locale                             = "zh_CN";
    untouched.record.localPlayerUpdatesPerSecond = 60;
    EXPECT_FALSE(configuration::parseConfigJson("not valid json", untouched));
    EXPECT_FALSE(configuration::parseConfigJson("[1, 2, 3]", untouched));
    EXPECT_EQ(untouched.locale, "zh_CN");
    EXPECT_EQ(untouched.record.localPlayerUpdatesPerSecond, 60);
}

} // namespace
} // namespace playback
