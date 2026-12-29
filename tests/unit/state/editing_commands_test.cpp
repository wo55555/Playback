#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/commands/AudioCommands.h"
#include "playback/state/editing/commands/CameraCommands.h"
#include "playback/state/editing/commands/ClipCommands.h"
#include "playback/state/editing/commands/CommandFactory.h"
#include "playback/state/editing/commands/CommandStack.h"
#include "playback/state/editing/commands/FreezeCommands.h"
#include "playback/state/editing/commands/MarkerCommands.h"
#include "playback/state/editing/commands/SpeedCommands.h"
#include "playback/state/editing/commands/TimeOfDayCommands.h"
#include "playback/state/editing/commands/TimelapseCommands.h"
#include "playback/state/editing/commands/VisibilityCommands.h"
#include "playback/state/editing/commands/WeatherCommands.h"
#include "playback/state/editing/models/SelectionModel.h"

#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "playback/visuals/ClientCameraCapture.h"

#include "testing/test_framework.h"

namespace playback::visuals {

namespace {
std::optional<keyframe::CameraRenderState> gStubCapturedCamera;
} // namespace

std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept { return gStubCapturedCamera; }

} // namespace playback::visuals

namespace playback::state::editing {
namespace {

using command::AddKeyframe;
using command::AddScene;
using command::AddTimeOfDayKeyframe;
using command::AddWeatherKeyframe;
using command::AddWeatherTrack;
using command::CommandFactory;
using command::CommandStack;
using command::DuplicateScene;
using command::HealClipCuts;
using command::MoveTimeOfDayKeyframe;
using command::MoveWeatherKeyframe;
using command::MoveWeatherKeyframes;
using command::RemoveWeatherTrack;
using command::SetCameraKeyframeMode;
using command::SetCameraKeyframeThirdPersonSettings;
using command::SetKeyframesMode;
using command::SetKeyframesSubject;
using command::SetSceneDaytimeOverride;
using command::SetSceneWeatherOverride;
using command::SetTimeOfDayKeyframeBezier;
using command::SetTimeOfDayTrackLocked;
using command::SetWeatherKeyframesValue;
using command::SetWeatherTrackEnabled;
using command::SetWeatherTrackLocked;
using command::SwitchScene;
using model::CameraEntity;
using model::CameraInterpolationType;
using model::CameraKeyframe;
using model::CameraKeyframeMode;
using model::Clip;
using model::EditorStateExt;
using model::KeyframeRef;
using model::MaxAudioVolume;
using model::MaxFreezeDelayTicks;
using model::MaxSpeedKeyframeValue;
using model::MaxTimelapseOutputTicks;
using model::MaxTimeOfDayTicks;
using model::MinFreezeDelayTicks;
using model::MinSpeedKeyframeValue;
using model::MinTimelapseOutputTicks;
using model::SceneVisibility;
using model::SelectedCamera;
using model::SelectedClip;
using model::SelectedClipCut;
using model::SelectedKeyframe;
using model::SelectedMarker;
using model::SelectedSpeedTrack;
using model::SelectionModel;
using model::WeatherOverride;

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

EditorStateExt makeTestState(int totalTicks = 200) {
    EditorStateExt state;
    state.totalTicks = totalTicks;
    CameraEntity cam;
    cam.id   = "cam_1";
    cam.name = "Camera 1";
    state.cameras.push_back(cam);
    ClipOps::ensureDefaultScene(state, "Scene 1", "Clip 1");
    return state;
}

EditorStateExt makeMultiCameraState(int totalTicks = 200) {
    EditorStateExt state = makeTestState(totalTicks);
    state.cameras[0].clips.push_back(makeClip("clip_1", 0, totalTicks));

    CameraEntity cam2;
    cam2.id   = "cam_2";
    cam2.name = "Camera 2";
    cam2.clips.push_back(makeClip("clip_2a", 0, 80, false));
    cam2.clips.push_back(makeClip("clip_2b", 120, totalTicks, true));
    state.cameras.push_back(std::move(cam2));

    CameraEntity cam3;
    cam3.id   = "cam_3";
    cam3.name = "Camera 3";
    cam3.clips.push_back(makeClip("clip_3", 0, totalTicks));
    state.cameras.push_back(std::move(cam3));

    return state;
}

TEST(ClipOpsTest, CollectsClipCutsAcrossEmptyFullSplitGapAndTrimmedTracks) {
    CameraEntity cam;
    cam.id = "cam_1";

    EXPECT_TRUE(ClipOps::collectCameraClipCuts(cam, 0).empty());

    {
        auto const cuts = ClipOps::collectCameraClipCuts(cam, 200);
        ASSERT_EQ(cuts.size(), 1u);
        EXPECT_EQ(cuts[0], (SelectedClipCut{"cam_1", 0, 200}));
        EXPECT_TRUE(cuts[0].isGap());
        EXPECT_FALSE(cuts[0].isSeam());
    }

    cam.clips = {makeClip("clip_1", 0, 200)};
    EXPECT_TRUE(ClipOps::collectCameraClipCuts(cam, 200).empty());

    cam.clips = {makeClip("clip_1", 0, 80), makeClip("clip_2", 80, 200)};
    {
        auto const cuts = ClipOps::collectCameraClipCuts(cam, 200);
        ASSERT_EQ(cuts.size(), 1u);
        EXPECT_EQ(cuts[0], (SelectedClipCut{"cam_1", 80, 80}));
        EXPECT_TRUE(cuts[0].isSeam());
        EXPECT_FALSE(cuts[0].isGap());
    }

    cam.clips = {makeClip("clip_1", 0, 60), makeClip("clip_2", 60, 140), makeClip("clip_3", 140, 200)};
    {
        auto const cuts = ClipOps::collectCameraClipCuts(cam, 200);
        ASSERT_EQ(cuts.size(), 2u);
        EXPECT_EQ(cuts[0], (SelectedClipCut{"cam_1", 60, 60}));
        EXPECT_EQ(cuts[1], (SelectedClipCut{"cam_1", 140, 140}));
    }

    cam.clips = {makeClip("clip_1", 0, 60), makeClip("clip_3", 140, 200)};
    {
        auto const cuts = ClipOps::collectCameraClipCuts(cam, 200);
        ASSERT_EQ(cuts.size(), 1u);
        EXPECT_EQ(cuts[0], (SelectedClipCut{"cam_1", 60, 140}));
        EXPECT_TRUE(cuts[0].isGap());
    }

    cam.clips = {makeClip("clip_1", 25, 175)};
    {
        auto const cuts = ClipOps::collectCameraClipCuts(cam, 200);
        ASSERT_EQ(cuts.size(), 2u);
        EXPECT_EQ(cuts[0], (SelectedClipCut{"cam_1", 0, 25}));
        EXPECT_EQ(cuts[1], (SelectedClipCut{"cam_1", 175, 200}));
    }
}

TEST(ClipOpsTest, ResolvesSelectedCameraAndKeyframeTargets) {
    using ClipOps::CameraKeyframeBlock;
    EditorStateExt state = makeMultiCameraState(200);
    SelectionModel sel;

    EXPECT_EQ(ClipOps::selectedCamera(state, sel), nullptr);

    sel.select(SelectedCamera{"cam_2"});
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), &state.cameras[1]);
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_2");

    sel.select(SelectedClip{"clip_2b"});
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), &state.cameras[1]);
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_2");

    sel.select(SelectedKeyframe{"cam_3", 40});
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), &state.cameras[2]);
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_3");

    sel.setKeyframes({
        {"cam_1", 10},
        {"cam_2", 30}
    });
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), &state.cameras[1]);

    sel.select(SelectedClipCut{"cam_2", 80, 120});
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), &state.cameras[1]);

    // Locked explicit selection returns empty without falling back.
    state.cameras[1].locked = true;
    EXPECT_TRUE(ClipOps::resolveKeyframeTargetCamera(state, sel).empty());
    EXPECT_EQ(ClipOps::resolveCameraKeyframeTarget(state, sel, 40).block, CameraKeyframeBlock::SelectedCameraLocked);
    state.cameras[1].locked = false;

    // Non-camera selection falls back to first enabled unlocked, then first unlocked.
    sel.select(SelectedSpeedTrack{});
    EXPECT_EQ(ClipOps::selectedCamera(state, sel), nullptr);
    auto target = ClipOps::resolveCameraKeyframeTarget(state, sel, 40);
    EXPECT_EQ(target.block, CameraKeyframeBlock::None);
    EXPECT_EQ(target.cameraId, "cam_1");

    state.cameras[0].keysByTick[40] = {};
    sel.select(SelectedCamera{"cam_1"});
    target = ClipOps::resolveCameraKeyframeTarget(state, sel, 40);
    EXPECT_EQ(target.block, CameraKeyframeBlock::KeyframeExists);
    EXPECT_TRUE(target.cameraId.empty());

    sel.select(SelectedMarker{"marker_1"});
    state.cameras[0].locked = true;
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_2");
    state.cameras[1].enabled = false;
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_3");
    state.cameras[2].enabled = false;
    EXPECT_EQ(ClipOps::resolveKeyframeTargetCamera(state, sel), "cam_2");

    for (auto& camera : state.cameras) camera.locked = true;
    EXPECT_EQ(ClipOps::resolveCameraKeyframeTarget(state, sel, 41).block, CameraKeyframeBlock::NoCamera);
    EXPECT_TRUE(ClipOps::resolveKeyframeTargetCamera(state, sel).empty());
}

TEST(ClipOpsTest, ResolvesExportToggleClipRespectingScopeAndLocks) {
    EditorStateExt state = makeMultiCameraState(200);
    SelectionModel sel;

    state.cameras[1].locked = true;
    sel.select(SelectedClip{"clip_2a"});
    {
        auto const hit = ClipOps::resolveExportToggleClip(state, sel, 150, 200);
        ASSERT_TRUE(static_cast<bool>(hit));
        EXPECT_EQ(hit.camera, &state.cameras[1]);
        EXPECT_EQ(hit.clip, &state.cameras[1].clips[0]);
    }
    state.cameras[1].locked = false;

    sel.select(SelectedCamera{"cam_2"});
    {
        auto const hit = ClipOps::resolveExportToggleClip(state, sel, 40, 200);
        ASSERT_TRUE(static_cast<bool>(hit));
        EXPECT_EQ(hit.clip->id, "clip_2a");
        EXPECT_FALSE(static_cast<bool>(ClipOps::resolveExportToggleClip(state, sel, 100, 200)));
    }

    sel.clear();
    state.cameras[1].keysByTick.emplace(0, CameraKeyframe{});
    {
        auto const hit = ClipOps::resolveExportToggleClip(state, sel, 40, 200);
        ASSERT_TRUE(static_cast<bool>(hit));
        EXPECT_EQ(hit.camera, &state.cameras[1]);
        EXPECT_EQ(hit.clip->id, "clip_2a");
    }

    state.cameras[1].locked = true;
    {
        auto const hit = ClipOps::resolveExportToggleClip(state, sel, 40, 200);
        ASSERT_TRUE(static_cast<bool>(hit));
        EXPECT_EQ(hit.camera, &state.cameras[0]);
        EXPECT_EQ(hit.clip->id, "clip_1");
    }

    state.cameras[0].locked = true;
    state.cameras[2].locked = true;
    {
        auto const hit = ClipOps::resolveExportToggleClip(state, sel, 40, 200);
        ASSERT_TRUE(static_cast<bool>(hit));
        EXPECT_EQ(hit.camera, &state.cameras[0]);
    }
}

TEST(CameraCommandsTest, AddsOverwritesAndUndoesKeyframesWithCapturedFovAndLockCheck) {
    EditorStateExt state = makeTestState(200);

    CameraKeyframe first;
    first.position          = {1.0f, 2.0f, 3.0f};
    first.yaw               = 45.0f;
    first.fov               = 65.0f;
    first.mode              = CameraKeyframeMode::Interpolated;
    first.interpolationType = CameraInterpolationType::CubicBezier;

    AddKeyframe addCmd("cam_1", 40, first);
    addCmd.execute(state);
    EXPECT_TRUE(addCmd.didChange());
    EXPECT_EQ(addCmd.label(), "playback.refactorEditor.history.addKeyframe");
    EXPECT_EQ(state.cameras[0].keysByTick.size(), 1u);
    EXPECT_NEAR(state.cameras[0].keysByTick.at(40).position.x, 1.0f, 1e-5f);

    CameraKeyframe replacement;
    replacement.position = {10.0f, 20.0f, 30.0f};
    replacement.yaw      = 90.0f;
    replacement.fov      = 80.0f;
    replacement.mode     = CameraKeyframeMode::ThirdPerson;
    replacement.subject  = "player-uuid-1";

    AddKeyframe replaceCmd("cam_1", 40, replacement);
    replaceCmd.execute(state);
    EXPECT_TRUE(replaceCmd.didChange());
    EXPECT_EQ(replaceCmd.label(), "playback.refactorEditor.history.replaceKeyframe");
    EXPECT_EQ(state.cameras[0].keysByTick.at(40).mode, CameraKeyframeMode::ThirdPerson);
    EXPECT_EQ(state.cameras[0].keysByTick.at(40).subject, "player-uuid-1");

    replaceCmd.undo(state);
    EXPECT_NEAR(state.cameras[0].keysByTick.at(40).position.x, 1.0f, 1e-5f);
    EXPECT_NEAR(state.cameras[0].keysByTick.at(40).yaw, 45.0f, 1e-5f);
    EXPECT_NEAR(state.cameras[0].keysByTick.at(40).fov, 65.0f, 1e-5f);
    EXPECT_EQ(state.cameras[0].keysByTick.at(40).mode, CameraKeyframeMode::Interpolated);
    EXPECT_EQ(state.cameras[0].keysByTick.at(40).interpolationType, CameraInterpolationType::CubicBezier);

    state.cameras[0].locked = true;
    AddKeyframe lockedCmd("cam_1", 40, replacement);
    lockedCmd.execute(state);
    EXPECT_FALSE(lockedCmd.didChange());
    state.cameras[0].locked = false;

    EditorStateExt emptyState              = makeTestState(200);
    playback::visuals::gStubCapturedCamera = playback::keyframe::CameraRenderState{0, 0, 0, 0, 0, 0, 92.5f};
    AddKeyframe capturedFovCmd("cam_1", 10);
    capturedFovCmd.execute(emptyState);
    playback::visuals::gStubCapturedCamera.reset();
    EXPECT_TRUE(capturedFovCmd.didChange());
    EXPECT_NEAR(emptyState.cameras[0].keysByTick.at(10).fov, CameraKeyframe{}.fov, 1e-5f);

    CameraKeyframe fpKey;
    fpKey.mode    = CameraKeyframeMode::FirstPerson;
    fpKey.subject = "uuid-a";
    emptyState.cameras[0].keysByTick.insert_or_assign(20, fpKey);
    AddKeyframe inheritCmd("cam_1", 30);
    inheritCmd.execute(emptyState);
    EXPECT_TRUE(inheritCmd.didChange());
    EXPECT_EQ(emptyState.cameras[0].keysByTick.at(30).mode, CameraKeyframeMode::Interpolated);
}

TEST(CameraCommandsTest, AutoFillsSubjectsAndAppliesBatchModeAndThirdPersonClamping) {
    EditorStateExt state = makeTestState(200);
    CameraKeyframe k10;
    k10.mode = CameraKeyframeMode::Interpolated;
    CameraKeyframe k20;
    k20.mode    = CameraKeyframeMode::FirstPerson;
    k20.subject = "uuid-prior";
    CameraKeyframe k30;
    k30.mode = CameraKeyframeMode::Interpolated;
    CameraKeyframe k40;
    k40.mode    = CameraKeyframeMode::Interpolated;
    k40.subject = "uuid-existing";
    state.cameras[0].keysByTick.emplace(10, k10);
    state.cameras[0].keysByTick.emplace(20, k20);
    state.cameras[0].keysByTick.emplace(30, k30);
    state.cameras[0].keysByTick.emplace(40, k40);

    SetCameraKeyframeMode cmd10("cam_1", 10, CameraKeyframeMode::FirstPerson, "uuid-default");
    cmd10.execute(state);
    EXPECT_TRUE(cmd10.didChange());
    EXPECT_EQ(state.cameras[0].keysByTick.at(10).subject, "uuid-default");

    SetCameraKeyframeMode cmd30("cam_1", 30, CameraKeyframeMode::ThirdPerson, "uuid-default");
    cmd30.execute(state);
    EXPECT_TRUE(cmd30.didChange());
    EXPECT_EQ(state.cameras[0].keysByTick.at(30).subject, "uuid-prior");

    SetCameraKeyframeMode cmd40("cam_1", 40, CameraKeyframeMode::FirstPerson, "uuid-default");
    cmd40.execute(state);
    EXPECT_EQ(state.cameras[0].keysByTick.at(40).subject, "uuid-existing");

    cmd30.undo(state);
    EXPECT_EQ(state.cameras[0].keysByTick.at(30).mode, CameraKeyframeMode::Interpolated);
    EXPECT_TRUE(state.cameras[0].keysByTick.at(30).subject.empty());

    // Batch mode & subject with locked camera skipped.
    CameraEntity lockedCam;
    lockedCam.id     = "cam_locked";
    lockedCam.locked = true;
    lockedCam.keysByTick.emplace(10, k10);
    state.cameras.push_back(lockedCam);

    std::vector<KeyframeRef> refs = {
        {"cam_1",      30, std::nullopt},
        {"cam_locked", 10, std::nullopt},
        {"cam_1",      10, std::nullopt},
    };
    SetKeyframesMode batchCmd(refs, CameraKeyframeMode::ThirdPerson, "uuid-follow");
    batchCmd.execute(state);
    EXPECT_TRUE(batchCmd.didChange());
    EXPECT_EQ(state.cameras[0].keysByTick.at(30).mode, CameraKeyframeMode::ThirdPerson);
    EXPECT_EQ(state.cameras[1].keysByTick.at(10).mode, CameraKeyframeMode::Interpolated);

    SetKeyframesSubject clearSubjectCmd(refs, "");
    clearSubjectCmd.execute(state);
    EXPECT_TRUE(clearSubjectCmd.didChange());
    EXPECT_TRUE(state.cameras[0].keysByTick.at(10).subject.empty());
    clearSubjectCmd.undo(state);
    EXPECT_EQ(state.cameras[0].keysByTick.at(10).subject, "uuid-default");

    // ThirdPerson settings preserve multi-turn yaw, allow soft upper limit on distance (>= 0), and clamp pitch/fov.
    CameraKeyframe settings;
    settings.thirdPersonCustom   = true;
    settings.thirdPersonDistance = -5.0f;
    settings.thirdPersonYaw      = 720.0f;
    settings.thirdPersonPitch    = 120.0f;
    settings.thirdPersonFov      = 210.0f;
    SetCameraKeyframeThirdPersonSettings tpCmd("cam_1", 30, settings);
    tpCmd.execute(state);
    EXPECT_TRUE(tpCmd.didChange());
    auto const& k = state.cameras[0].keysByTick.at(30);
    EXPECT_NEAR(k.thirdPersonYaw, 720.0f, 1e-5f);
    EXPECT_NEAR(k.thirdPersonPitch, 89.9f, 1e-4f);
    EXPECT_NEAR(k.thirdPersonDistance, 0.0f, 1e-5f);
    EXPECT_NEAR(k.thirdPersonFov, 179.0f, 1e-4f);

    // Values > 32.0f round-trip without upper clamping.
    for (float const largeDistance : {64.0f, 120.0f}) {
        CameraKeyframe largeSettings      = k;
        largeSettings.thirdPersonDistance = largeDistance;
        SetCameraKeyframeThirdPersonSettings largeCmd("cam_1", 30, largeSettings);
        largeCmd.execute(state);
        EXPECT_TRUE(largeCmd.didChange());
        EXPECT_NEAR(state.cameras[0].keysByTick.at(30).thirdPersonDistance, largeDistance, 1e-5f);
    }
}

TEST(ClipCommandsTest, HealClipCutsRestoresSeamsGapsKeyframesAndRespectsLocks) {
    // Single seam ORs exportEnabled and undoes cleanly.
    {
        EditorStateExt state   = makeTestState(200);
        state.cameras[0].clips = {makeClip("c1", 0, 80, false), makeClip("c2", 80, 200, true)};
        HealClipCuts cmd({
            {"cam_1", 80, 80}
        });
        cmd.execute(state);
        EXPECT_TRUE(cmd.didChange());
        EXPECT_EQ(cmd.label(), "playback.refactorEditor.history.restoreClips");
        ASSERT_EQ(state.cameras[0].clips.size(), 1u);
        EXPECT_EQ(state.cameras[0].clips[0].inTick, 0);
        EXPECT_EQ(state.cameras[0].clips[0].outTick, 200);
        EXPECT_TRUE(state.cameras[0].clips[0].exportEnabled);
        EXPECT_TRUE(ClipOps::collectCameraClipCuts(state.cameras[0], 200).empty());

        cmd.undo(state);
        ASSERT_EQ(state.cameras[0].clips.size(), 2u);
        EXPECT_FALSE(state.cameras[0].clips[0].exportEnabled);
    }

    // Combined keyframe deletion + seam heal + undo.
    {
        EditorStateExt state = makeTestState(200);
        state.cameras[0].keysByTick.emplace(40, CameraKeyframe{});
        state.cameras[0].keysByTick.emplace(100, CameraKeyframe{});
        state.cameras[0].clips = {makeClip("c1", 0, 80), makeClip("c2", 80, 200)};

        HealClipCuts cmd(
            {
                {"cam_1", 80, 80}
        },
            {{"cam_1", 40, std::nullopt}}
        );
        cmd.execute(state);
        EXPECT_TRUE(cmd.didChange());
        EXPECT_EQ(cmd.label(), "playback.refactorEditor.history.deleteKeyframesAndRestoreClips");
        EXPECT_EQ(state.cameras[0].clips.size(), 1u);
        EXPECT_FALSE(state.cameras[0].keysByTick.contains(40));
        EXPECT_TRUE(state.cameras[0].keysByTick.contains(100));

        cmd.undo(state);
        EXPECT_EQ(state.cameras[0].clips.size(), 2u);
        EXPECT_TRUE(state.cameras[0].keysByTick.contains(40));
    }

    // Trimmed edges and locked clips/cameras.
    {
        EditorStateExt state    = makeTestState(200);
        state.cameras[0].locked = true;
        state.cameras[0].clips  = {makeClip("c1", 0, 80), makeClip("c2", 80, 200)};

        CameraEntity cam2;
        cam2.id    = "cam_2";
        cam2.clips = {makeClip("c2_1", 0, 80, true, true), makeClip("c2_2", 80, 200)};
        state.cameras.push_back(cam2);

        CameraEntity cam3;
        cam3.id    = "cam_3";
        cam3.clips = {makeClip("c3_1", 0, 60, true, true), makeClip("c3_2", 140, 200)};
        state.cameras.push_back(cam3);

        HealClipCuts cmd({
            {"cam_1", 80, 80 },
            {"cam_2", 80, 80 },
            {"cam_3", 60, 140}
        });
        cmd.execute(state);
        EXPECT_TRUE(cmd.didChange());
        EXPECT_EQ(state.cameras[0].clips.size(), 2u);
        EXPECT_EQ(state.cameras[1].clips.size(), 2u);
        EXPECT_EQ(state.cameras[2].clips[1].inTick, 60);
        EXPECT_EQ(state.cameras[2].clips[1].outTick, 200);
    }
}

TEST(SceneAndVisibilityCommandsTest, PreservesVisibilityAcrossScenesAndUndoesFilterChanges) {
    EditorStateExt state = makeTestState(200);
    state.visibility.setHidden("player-1", true);
    state.visibility.hideItemDrops = true;
    ClipOps::syncActiveSceneFromWorking(state);
    SceneVisibility const firstVis = state.visibility;

    AddScene add("Scene 2");
    add.execute(state);
    EXPECT_TRUE(add.didChange());
    EXPECT_TRUE(state.visibility.isDefault());
    std::string const secondId = state.activeSceneId;

    state.visibility.hideProjectiles = true;
    SceneVisibility const secondVis  = state.visibility;

    SwitchScene toFirst(state.scenes.front().id);
    toFirst.execute(state);
    EXPECT_TRUE(toFirst.didChange());
    EXPECT_EQ(state.visibility, firstVis);

    SwitchScene toSecond(secondId);
    toSecond.execute(state);
    EXPECT_EQ(state.visibility, secondVis);
    toSecond.undo(state);
    EXPECT_EQ(state.visibility, firstVis);

    DuplicateScene dup(state.scenes.front().id, "Copy");
    dup.execute(state);
    EXPECT_TRUE(dup.didChange());
    EXPECT_EQ(state.scenes.size(), 3u);
    EXPECT_EQ(state.visibility, firstVis);

    // CommandStack + Visibility commands.
    CommandStack stack;
    stack.markSaved();
    EXPECT_TRUE(stack.isAtSavedState());

    EXPECT_TRUE(stack.push(CommandFactory::createSetEntityHidden({"entity:5", "uuid-b", "entity:5"}, true), state));
    EXPECT_EQ(stack.undoLabel(), "playback.refactorEditor.history.hideEntities");
    EXPECT_FALSE(stack.isAtSavedState());
    EXPECT_TRUE(state.visibility.isHidden("entity:5"));
    EXPECT_TRUE(state.visibility.isHidden("uuid-b"));

    EXPECT_FALSE(stack.push(CommandFactory::createSetEntityHidden({"uuid-b", "entity:5"}, true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createSetEntityHidden({}, true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createSetEntityHidden({"missing"}, false), state));

    SceneVisibility filter;
    filter.hideParticles  = true;
    filter.hiddenEntities = {"b", "a", "b"};
    EXPECT_TRUE(stack.push(CommandFactory::createSetVisibilityFilter(filter), state));
    EXPECT_EQ(stack.undoLabel(), "playback.refactorEditor.history.setVisibilityFilter");
    EXPECT_EQ(state.visibility.hiddenEntities, (std::vector<std::string>{"a", "b"}));
    EXPECT_TRUE(state.visibility.hideParticles);

    EXPECT_TRUE(stack.push(CommandFactory::createShowAllEntities(), state));
    EXPECT_EQ(stack.undoLabel(), "playback.refactorEditor.history.showAllEntities");
    EXPECT_TRUE(state.visibility.hiddenEntities.empty());
    EXPECT_TRUE(state.visibility.hideParticles);

    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.visibility.hiddenEntities, (std::vector<std::string>{"a", "b"}));
    EXPECT_TRUE(stack.redo(state));
    EXPECT_TRUE(state.visibility.hiddenEntities.empty());

    while (stack.canUndo()) {
        EXPECT_TRUE(stack.undo(state));
    }
    EXPECT_TRUE(stack.isAtSavedState());
}

TEST(TimeOfDayCommandsTest, ExecutesMovesLocksSceneOverridesAndUndoes) {
    EditorStateExt state = makeTestState(200);

    AddTimeOfDayKeyframe addCmd(40, 1000, CameraInterpolationType::Smooth);
    addCmd.execute(state);
    EXPECT_TRUE(addCmd.didChange());
    EXPECT_EQ(addCmd.label(), "playback.refactorEditor.history.addTimeOfDayKeyframe");
    EXPECT_TRUE(state.timeOfDayTrack.present);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 1000);

    SetTimeOfDayKeyframeBezier bezierCmd(40, {0.1f, 0.9f}, {0.2f, 0.8f});
    bezierCmd.execute(state);
    EXPECT_TRUE(bezierCmd.didChange());

    // Overwrite preserves Smooth interpolation & bezier controls.
    AddTimeOfDayKeyframe replaceCmd(40, 13000);
    replaceCmd.execute(state);
    EXPECT_TRUE(replaceCmd.didChange());
    EXPECT_EQ(replaceCmd.label(), "playback.refactorEditor.history.replaceTimeOfDayKeyframe");
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 13000);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::Smooth);
    EXPECT_NEAR(state.timeOfDayTrack.keysByTick.at(40).bezierCtrl1.x, 0.1f, 1e-5f);

    replaceCmd.undo(state);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 1000);
    replaceCmd.execute(state);

    MoveTimeOfDayKeyframe moveCmd(40, 80);
    moveCmd.execute(state);
    EXPECT_TRUE(moveCmd.didChange());
    EXPECT_FALSE(state.timeOfDayTrack.keysByTick.contains(40));
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(80).timeOfDay, 13000);
    moveCmd.undo(state);
    EXPECT_TRUE(state.timeOfDayTrack.keysByTick.contains(40));

    SetTimeOfDayTrackLocked lockCmd(true);
    lockCmd.execute(state);
    EXPECT_TRUE(lockCmd.didChange());
    AddTimeOfDayKeyframe lockedAdd(90, 6000);
    lockedAdd.execute(state);
    EXPECT_FALSE(lockedAdd.didChange());
    lockCmd.undo(state);

    SetSceneDaytimeOverride daytimeCmd(true, 999999);
    daytimeCmd.execute(state);
    EXPECT_TRUE(daytimeCmd.didChange());
    EXPECT_EQ(state.daytimeOverrideTicks, MaxTimeOfDayTicks);
    daytimeCmd.undo(state);
    EXPECT_FALSE(state.daytimeOverrideEnabled);

    SetSceneWeatherOverride weatherCmd(WeatherOverride::Thunder);
    weatherCmd.execute(state);
    EXPECT_EQ(state.weatherOverride, WeatherOverride::Thunder);
    weatherCmd.undo(state);
    EXPECT_EQ(state.weatherOverride, WeatherOverride::Recorded);
}

TEST(TimeOfDayCommandsTest, ExplicitLinearOverwritesSmoothWhileOmittedPreserves) {
    EditorStateExt state = makeTestState(200);

    AddTimeOfDayKeyframe addSmooth(40, 1000, CameraInterpolationType::Smooth);
    addSmooth.execute(state);
    ASSERT_EQ(state.timeOfDayTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::Smooth);

    AddTimeOfDayKeyframe omittedReplace(40, 2000);
    omittedReplace.execute(state);
    EXPECT_TRUE(omittedReplace.didChange());
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 2000);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::Smooth);

    AddTimeOfDayKeyframe explicitLinear(40, 3000, CameraInterpolationType::Linear);
    explicitLinear.execute(state);
    EXPECT_TRUE(explicitLinear.didChange());
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 3000);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::Linear);

    explicitLinear.undo(state);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).timeOfDay, 2000);
    EXPECT_EQ(state.timeOfDayTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::Smooth);
}

TEST(WeatherCommandsTest, ExecutesBatchEditsMovesLocksAndTrackRemovalWithUndo) {
    EditorStateExt state = makeTestState(200);

    AddWeatherTrack addTrack;
    addTrack.execute(state);
    EXPECT_TRUE(addTrack.didChange());
    EXPECT_TRUE(state.weatherTrack.present);

    AddWeatherKeyframe addKey1(40, WeatherOverride::Rain);
    addKey1.execute(state);
    EXPECT_TRUE(addKey1.didChange());

    AddWeatherKeyframe addSame(40, WeatherOverride::Rain);
    addSame.execute(state);
    EXPECT_FALSE(addSame.didChange());

    AddWeatherKeyframe updateKey(40, WeatherOverride::Thunder);
    updateKey.execute(state);
    EXPECT_TRUE(updateKey.didChange());
    EXPECT_EQ(updateKey.label(), "playback.refactorEditor.history.updateWeatherKeyframe");
    updateKey.undo(state);
    EXPECT_EQ(state.weatherTrack.keysByTick.at(40).weather, WeatherOverride::Rain);

    AddWeatherKeyframe addKey2(80, WeatherOverride::Clear);
    addKey2.execute(state);

    SetWeatherKeyframesValue setBatch({40, 80, 999}, WeatherOverride::Overcast);
    setBatch.execute(state);
    EXPECT_TRUE(setBatch.didChange());
    EXPECT_EQ(state.weatherTrack.keysByTick.at(40).weather, WeatherOverride::Overcast);
    EXPECT_EQ(state.weatherTrack.keysByTick.at(80).weather, WeatherOverride::Overcast);
    setBatch.undo(state);
    EXPECT_EQ(state.weatherTrack.keysByTick.at(80).weather, WeatherOverride::Clear);

    MoveWeatherKeyframe moveCollide(40, 80);
    moveCollide.execute(state);
    EXPECT_FALSE(moveCollide.didChange());

    MoveWeatherKeyframes moveMulti({40, 80}, 10);
    moveMulti.execute(state);
    EXPECT_TRUE(moveMulti.didChange());
    EXPECT_TRUE(state.weatherTrack.keysByTick.contains(50));
    EXPECT_TRUE(state.weatherTrack.keysByTick.contains(90));
    moveMulti.undo(state);
    EXPECT_TRUE(state.weatherTrack.keysByTick.contains(40));

    SetWeatherTrackLocked lockCmd(true);
    lockCmd.execute(state);
    RemoveWeatherTrack blockedRemove;
    blockedRemove.execute(state);
    EXPECT_FALSE(blockedRemove.didChange());

    SetWeatherTrackEnabled disableCmd(false);
    disableCmd.execute(state);
    EXPECT_TRUE(disableCmd.didChange());
    EXPECT_FALSE(state.weatherTrack.enabled);
    disableCmd.undo(state);
    EXPECT_TRUE(state.weatherTrack.enabled);
    lockCmd.undo(state);

    RemoveWeatherTrack removeTrack;
    removeTrack.execute(state);
    EXPECT_TRUE(removeTrack.didChange());
    EXPECT_FALSE(state.weatherTrack.isVisible());
    removeTrack.undo(state);
    EXPECT_TRUE(state.weatherTrack.isVisible());
    EXPECT_EQ(state.weatherTrack.keysByTick.size(), 2u);
}

TEST(SpeedCommandsTest, ExecutesKeyframesInterpolationLocksAndUndoRedo) {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    EXPECT_TRUE(stack.push(CommandFactory::createAddSpeedTrack(), state));
    EXPECT_TRUE(state.speedTrack.present);
    EXPECT_FALSE(stack.push(CommandFactory::createAddSpeedTrack(), state));

    // Speed values clamp to [MinSpeedKeyframeValue, MaxSpeedKeyframeValue].
    EXPECT_TRUE(stack.push(CommandFactory::createAddSpeedKeyframe(40, 99.0f), state));
    EXPECT_NEAR(state.speedTrack.keysByTick.at(40).speed, MaxSpeedKeyframeValue, 1e-5f);
    EXPECT_TRUE(stack.push(CommandFactory::createAddSpeedKeyframe(80, 0.0f), state));
    EXPECT_NEAR(state.speedTrack.keysByTick.at(80).speed, MinSpeedKeyframeValue, 1e-5f);

    EXPECT_TRUE(stack.push(CommandFactory::createSetSpeedKeyframeValue(40, 2.5f), state));
    EXPECT_NEAR(state.speedTrack.keysByTick.at(40).speed, 2.5f, 1e-5f);

    EXPECT_TRUE(
        stack.push(CommandFactory::createSetSpeedKeyframeInterpolation(40, CameraInterpolationType::CubicBezier), state)
    );
    EXPECT_EQ(state.speedTrack.keysByTick.at(40).interpolationType, CameraInterpolationType::CubicBezier);

    EXPECT_TRUE(
        stack.push(CommandFactory::createSetSpeedKeyframeBezierControls(40, {-0.5f, 0.25f}, {1.5f, 0.75f}), state)
    );
    EXPECT_NEAR(state.speedTrack.keysByTick.at(40).bezierCtrl1.x, 0.0f, 1e-5f);
    EXPECT_NEAR(state.speedTrack.keysByTick.at(40).bezierCtrl2.x, 1.0f, 1e-5f);

    EXPECT_FALSE(stack.push(CommandFactory::createMoveSpeedKeyframe(40, 80), state));
    EXPECT_TRUE(stack.push(CommandFactory::createMoveSpeedKeyframe(40, 60), state));
    EXPECT_FALSE(state.speedTrack.keysByTick.contains(40));
    EXPECT_TRUE(state.speedTrack.keysByTick.contains(60));

    // Locked blocks value/keyframe/remove mutations, but Enabled toggle remains allowed.
    EXPECT_TRUE(stack.push(CommandFactory::createSetSpeedTrackLocked(true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createDeleteSpeedKeyframe(60), state));
    EXPECT_FALSE(stack.push(CommandFactory::createClearSpeedKeyframes(), state));
    EXPECT_FALSE(stack.push(CommandFactory::createRemoveSpeedTrack(), state));
    EXPECT_TRUE(stack.push(CommandFactory::createSetSpeedTrackEnabled(false), state));
    EXPECT_FALSE(state.speedTrack.enabled);
    EXPECT_TRUE(stack.push(CommandFactory::createSetSpeedTrackLocked(false), state));

    EXPECT_TRUE(stack.push(CommandFactory::createDeleteSpeedKeyframe(80), state));
    EXPECT_EQ(state.speedTrack.keysByTick.size(), 1u);
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.speedTrack.keysByTick.size(), 2u);
    EXPECT_TRUE(stack.redo(state));
    EXPECT_EQ(state.speedTrack.keysByTick.size(), 1u);

    EXPECT_TRUE(stack.push(CommandFactory::createClearSpeedKeyframes(), state));
    EXPECT_TRUE(state.speedTrack.keysByTick.empty());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.speedTrack.keysByTick.size(), 1u);

    EXPECT_TRUE(stack.push(CommandFactory::createRemoveSpeedTrack(), state));
    EXPECT_FALSE(state.speedTrack.isVisible());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_TRUE(state.speedTrack.isVisible());
    EXPECT_EQ(state.speedTrack.keysByTick.size(), 1u);
}

TEST(FreezeCommandsTest, ExecutesClampedFreezeKeysMovesLocksAndUndoRedo) {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    EXPECT_TRUE(stack.push(CommandFactory::createAddFreezeTrack(), state));
    EXPECT_TRUE(state.freezeTrack.present);

    EXPECT_TRUE(stack.push(CommandFactory::createAddFreezeKeyframe(20, true, 99), state));
    EXPECT_EQ(state.freezeTrack.keysByTick.at(20).frozenDelay, MaxFreezeDelayTicks);
    EXPECT_TRUE(stack.push(CommandFactory::createAddFreezeKeyframe(50, false, -3), state));
    EXPECT_EQ(state.freezeTrack.keysByTick.at(50).frozenDelay, MinFreezeDelayTicks);
    EXPECT_FALSE(state.freezeTrack.keysByTick.at(50).frozen);

    EXPECT_TRUE(stack.push(CommandFactory::createSetFreezeKeyframe(50, true, 4), state));
    EXPECT_TRUE(state.freezeTrack.keysByTick.at(50).frozen);
    EXPECT_EQ(state.freezeTrack.keysByTick.at(50).frozenDelay, 4);

    EXPECT_TRUE(stack.push(CommandFactory::createMoveFreezeKeyframe(50, 70), state));
    EXPECT_TRUE(state.freezeTrack.keysByTick.contains(70));
    EXPECT_FALSE(state.freezeTrack.keysByTick.contains(50));

    EXPECT_TRUE(stack.push(CommandFactory::createSetFreezeTrackLocked(true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createDeleteFreezeKeyframe(70), state));
    EXPECT_TRUE(stack.push(CommandFactory::createSetFreezeTrackEnabled(false), state));
    EXPECT_FALSE(state.freezeTrack.enabled);
    EXPECT_TRUE(stack.push(CommandFactory::createSetFreezeTrackLocked(false), state));

    EXPECT_TRUE(stack.push(CommandFactory::createDeleteFreezeKeyframe(70), state));
    EXPECT_EQ(state.freezeTrack.keysByTick.size(), 1u);
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.freezeTrack.keysByTick.size(), 2u);

    EXPECT_TRUE(stack.push(CommandFactory::createClearFreezeKeyframes(), state));
    EXPECT_TRUE(state.freezeTrack.keysByTick.empty());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.freezeTrack.keysByTick.size(), 2u);

    EXPECT_TRUE(stack.push(CommandFactory::createRemoveFreezeTrack(), state));
    EXPECT_FALSE(state.freezeTrack.isVisible());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_TRUE(state.freezeTrack.isVisible());
    EXPECT_EQ(state.freezeTrack.keysByTick.size(), 2u);
}

TEST(MarkerCommandsTest, AddsMovesRenamesDeletesMarkersAndUndoesCollisions) {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    EXPECT_TRUE(stack.push(CommandFactory::createAddMarker({}, 100, "Mid"), state));
    EXPECT_TRUE(stack.push(CommandFactory::createAddMarker({}, 20, "Start"), state));
    ASSERT_EQ(state.markers.size(), 2u);
    EXPECT_EQ(state.markers[0].id, "marker_2");
    EXPECT_EQ(state.markers[0].tick, 20);
    EXPECT_EQ(state.markers[1].id, "marker_1");
    EXPECT_EQ(state.markers[1].tick, 100);

    // Duplicate tick or duplicate id is rejected.
    EXPECT_FALSE(stack.push(CommandFactory::createAddMarker("custom", 100, "DupTick"), state));
    EXPECT_FALSE(stack.push(CommandFactory::createAddMarker("marker_1", 120, "DupId"), state));

    EXPECT_TRUE(stack.push(CommandFactory::createRenameMarker("marker_1", "Climax"), state));
    EXPECT_EQ(state.markers[1].label, "Climax");
    EXPECT_FALSE(stack.push(CommandFactory::createRenameMarker("marker_1", "Climax"), state));

    EXPECT_FALSE(stack.push(CommandFactory::createMoveMarker("marker_2", 100), state));
    EXPECT_TRUE(stack.push(CommandFactory::createMoveMarker("marker_2", 150), state));
    EXPECT_EQ(state.markers[0].id, "marker_1");
    EXPECT_EQ(state.markers[1].id, "marker_2");
    EXPECT_EQ(state.markers[1].tick, 150);

    EXPECT_TRUE(stack.push(CommandFactory::createDeleteMarker("marker_1"), state));
    ASSERT_EQ(state.markers.size(), 1u);

    EXPECT_TRUE(stack.undo(state));
    ASSERT_EQ(state.markers.size(), 2u);
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.markers[0].tick, 20);
    EXPECT_TRUE(stack.redo(state));
    EXPECT_EQ(state.markers[1].tick, 150);
}

TEST(TimelapseCommandsTest, ExecutesClampedOutputTicksMovesLocksAndUndoRedo) {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    EXPECT_TRUE(stack.push(CommandFactory::createAddTimelapseTrack(), state));
    EXPECT_TRUE(state.timelapseTrack.present);

    EXPECT_TRUE(stack.push(CommandFactory::createAddTimelapseKeyframe(0, -10), state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.at(0).outputTicks, MinTimelapseOutputTicks);
    EXPECT_TRUE(stack.push(CommandFactory::createAddTimelapseKeyframe(100, MaxTimelapseOutputTicks + 100), state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.at(100).outputTicks, MaxTimelapseOutputTicks);

    EXPECT_TRUE(stack.push(CommandFactory::createSetTimelapseKeyframeOutputTicks(100, 40), state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.at(100).outputTicks, 40);

    EXPECT_TRUE(stack.push(CommandFactory::createMoveTimelapseKeyframe(100, 120), state));
    EXPECT_TRUE(state.timelapseTrack.keysByTick.contains(120));
    EXPECT_FALSE(state.timelapseTrack.keysByTick.contains(100));

    EXPECT_TRUE(stack.push(CommandFactory::createSetTimelapseTrackLocked(true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createDeleteTimelapseKeyframe(120), state));
    EXPECT_TRUE(stack.push(CommandFactory::createSetTimelapseTrackEnabled(false), state));
    EXPECT_FALSE(state.timelapseTrack.enabled);
    EXPECT_TRUE(stack.push(CommandFactory::createSetTimelapseTrackLocked(false), state));

    EXPECT_TRUE(stack.push(CommandFactory::createDeleteTimelapseKeyframe(120), state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.size(), 1u);
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.size(), 2u);

    EXPECT_TRUE(stack.push(CommandFactory::createClearTimelapseKeyframes(), state));
    EXPECT_TRUE(state.timelapseTrack.keysByTick.empty());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.timelapseTrack.keysByTick.size(), 2u);

    EXPECT_TRUE(stack.push(CommandFactory::createRemoveTimelapseTrack(), state));
    EXPECT_FALSE(state.timelapseTrack.isVisible());
    EXPECT_TRUE(stack.undo(state));
    EXPECT_TRUE(state.timelapseTrack.isVisible());
    EXPECT_EQ(state.timelapseTrack.keysByTick.size(), 2u);
}

TEST(AudioCommandsTest, ExecutesTracksClipsPropsLocksAndUndoRedo) {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    EXPECT_TRUE(stack.push(CommandFactory::createAddAudioTrack(), state));
    ASSERT_EQ(state.audioTracks.size(), 1u);
    std::string const trackId = state.audioTracks[0].id;

    EXPECT_TRUE(stack.push(CommandFactory::createRenameAudioTrack(trackId, "Music"), state));
    EXPECT_EQ(state.audioTracks[0].name, "Music");
    EXPECT_FALSE(stack.push(CommandFactory::createRenameAudioTrack(trackId, ""), state));

    EXPECT_TRUE(stack.push(CommandFactory::createSetAudioTrackVolume(trackId, 5.0f), state));
    EXPECT_NEAR(state.audioTracks[0].volume, MaxAudioVolume, 1e-5f);
    EXPECT_TRUE(stack.push(CommandFactory::createSetAudioTrackMuted(trackId, true), state));
    EXPECT_TRUE(state.audioTracks[0].muted);

    EXPECT_TRUE(stack.push(CommandFactory::createAddAudioClip(trackId, "audio/bgm_loop.ogg", 80), state));
    EXPECT_TRUE(stack.push(CommandFactory::createAddAudioClip(trackId, "audio/intro.wav", 10, "Intro"), state));
    ASSERT_EQ(state.audioTracks[0].clips.size(), 2u);
    EXPECT_EQ(state.audioTracks[0].clips[0].name, "Intro");
    EXPECT_EQ(state.audioTracks[0].clips[1].name, "bgm_loop");
    std::string const bgmClipId = state.audioTracks[0].clips[1].id;

    EXPECT_TRUE(stack.push(CommandFactory::createMoveAudioClip(trackId, bgmClipId, 5), state));
    EXPECT_EQ(state.audioTracks[0].clips[0].id, bgmClipId);
    EXPECT_EQ(state.audioTracks[0].clips[0].startTick, 5);

    EXPECT_TRUE(stack.push(
        CommandFactory::createSetAudioClipProps(trackId, bgmClipId, "sfx/impact.ogg", -2.0, 4.5, 1.5f, true),
        state
    ));
    EXPECT_EQ(state.audioTracks[0].clips[0].name, "impact");
    EXPECT_NEAR(state.audioTracks[0].clips[0].trimStartSeconds, 0.0, 1e-6);
    EXPECT_NEAR(state.audioTracks[0].clips[0].durationSeconds, 4.5, 1e-6);
    EXPECT_NEAR(state.audioTracks[0].clips[0].volume, 1.5f, 1e-5f);
    EXPECT_TRUE(state.audioTracks[0].clips[0].muted);

    EXPECT_TRUE(stack.push(CommandFactory::createSetAudioTrackLocked(trackId, true), state));
    EXPECT_FALSE(stack.push(CommandFactory::createRemoveAudioClip(trackId, bgmClipId), state));
    EXPECT_FALSE(stack.push(CommandFactory::createRemoveAudioTrack(trackId), state));
    EXPECT_TRUE(stack.push(CommandFactory::createSetAudioTrackLocked(trackId, false), state));

    EXPECT_TRUE(stack.push(CommandFactory::createRemoveAudioClip(trackId, bgmClipId), state));
    EXPECT_EQ(state.audioTracks[0].clips.size(), 1u);
    EXPECT_TRUE(stack.undo(state));
    EXPECT_EQ(state.audioTracks[0].clips.size(), 2u);

    EXPECT_TRUE(stack.push(CommandFactory::createRemoveAudioTrack(trackId), state));
    EXPECT_TRUE(state.audioTracks.empty());
    EXPECT_TRUE(stack.undo(state));
    ASSERT_EQ(state.audioTracks.size(), 1u);
    EXPECT_EQ(state.audioTracks[0].clips.size(), 2u);
    EXPECT_TRUE(stack.redo(state));
    EXPECT_TRUE(state.audioTracks.empty());
}

} // namespace
} // namespace playback::state::editing
