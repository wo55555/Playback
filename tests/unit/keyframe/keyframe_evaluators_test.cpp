#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/KeyframeTrack.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"

#include <cmath>
#include <limits>
#include <string>

#include "playback/state/editing/ClipOps.h"
#include "testing/test_framework.h"

namespace playback::keyframe {
namespace {

namespace ClipOps = playback::state::editing::ClipOps;
using playback::state::editing::model::CameraEntity;
using playback::state::editing::model::CameraInterpolationType;
using playback::state::editing::model::CameraKeyframe;
using playback::state::editing::model::CameraKeyframeMode;
using playback::state::editing::model::Clip;
using playback::state::editing::model::EditorStateExt;
using playback::state::editing::model::FreezeKeyframe;
using playback::state::editing::model::FreezeTrack;
using playback::state::editing::model::MaxSpeedKeyframeValue;
using playback::state::editing::model::SpeedKeyframe;
using playback::state::editing::model::SpeedTrack;
using playback::state::editing::model::TimelapseKeyframe;
using playback::state::editing::model::TimelapseTrack;
using playback::state::editing::model::TimeOfDayKeyframe;
using playback::state::editing::model::TimeOfDayTrack;
using playback::state::editing::model::Vec3;
using playback::state::editing::model::WeatherKeyframe;
using playback::state::editing::model::WeatherOverride;
using playback::state::editing::model::WeatherTrack;

CameraKeyframe
makeOrbitKey(CameraInterpolationType interp, Vec3 offset, float distance, float yaw, float pitch, float roll = 0.0f) {
    CameraKeyframe k;
    k.interpolationType   = interp;
    k.position            = offset;
    k.thirdPersonDistance = distance;
    k.yaw                 = yaw;
    k.pitch               = pitch;
    k.roll                = roll;
    return k;
}

EditorStateExt makeProject(int totalTicks = 200) {
    EditorStateExt project;
    project.totalTicks = totalTicks;
    CameraEntity cam;
    cam.id   = "camera_1";
    cam.name = "Camera 1";
    Clip clip;
    clip.id      = "clip_1";
    clip.name    = "Clip 1";
    clip.inTick  = 0;
    clip.outTick = totalTicks;
    cam.clips.push_back(clip);
    project.cameras.push_back(cam);
    ClipOps::ensureDefaultScene(project, "Scene 1", "Clip 1");
    return project;
}

TEST(KeyframeTrackTest, PreservesMultiTurnYawWhenUnwrappedAndWrapsShortestArcWhenEnabled) {
    KeyframeTrack::KeyMap keys360{
        {0,  makeOrbitKey(CameraInterpolationType::Linear, {0.0f, 1.0f, -2.0f}, 2.0f, 0.0f,   -20.0f, 170.0f) },
        {20, makeOrbitKey(CameraInterpolationType::Linear, {4.0f, 3.0f, 2.0f},  8.0f, 360.0f, 40.0f,  -170.0f)},
    };
    KeyframeTrack rawTrack360(keys360, false);
    auto const    mid360 = rawTrack360.createChange(10.0L);
    ASSERT_TRUE(mid360.has_value());
    EXPECT_NEAR(mid360->position.x, 2.0f, 1e-2f);
    EXPECT_NEAR(mid360->position.y, 2.0f, 1e-2f);
    EXPECT_NEAR(mid360->position.z, 0.0f, 1e-2f);
    EXPECT_NEAR(mid360->distance(), 5.0f, 1e-2f);
    EXPECT_NEAR(mid360->yaw, 180.0f, 1e-2f);
    EXPECT_NEAR(mid360->pitch, 10.0f, 1e-2f);
    EXPECT_NEAR(std::abs(mid360->roll), 180.0f, 1e-2f);

    KeyframeTrack wrappedTrack360(keys360, true);
    auto const    wrappedMid360 = wrappedTrack360.createChange(10.0L);
    ASSERT_TRUE(wrappedMid360.has_value());
    EXPECT_NEAR(wrappedMid360->yaw, 0.0f, 1e-2f);

    KeyframeTrack::KeyMap seamKeys{
        {0,  makeOrbitKey(CameraInterpolationType::Linear, {}, 0.0f, 170.0f,  0.0f)},
        {20, makeOrbitKey(CameraInterpolationType::Linear, {}, 0.0f, -170.0f, 0.0f)},
    };
    KeyframeTrack seamWrapped(seamKeys, true);
    auto const    seamMid = seamWrapped.createChange(10.0L);
    ASSERT_TRUE(seamMid.has_value());
    EXPECT_NEAR(std::abs(seamMid->yaw), 180.0f, 1e-2f);
}

TEST(KeyframeTrackTest, InterpolatesSmoothHermiteAndCubicBezierWithMultiTurnAngles) {
    KeyframeTrack::KeyMap smoothKeys{
        {0,  makeOrbitKey(CameraInterpolationType::Smooth, {0.0f, 0.0f, 0.0f}, 2.0f, 0.0f,   -30.0f, 170.0f) },
        {20, makeOrbitKey(CameraInterpolationType::Smooth, {2.0f, 1.0f, 0.0f}, 4.0f, 180.0f, -10.0f, -170.0f)},
        {40, makeOrbitKey(CameraInterpolationType::Smooth, {4.0f, 2.0f, 0.0f}, 6.0f, 360.0f, 10.0f,  170.0f) },
        {60, makeOrbitKey(CameraInterpolationType::Smooth, {6.0f, 3.0f, 0.0f}, 8.0f, 540.0f, 30.0f,  -170.0f)},
    };
    KeyframeTrack rawSmooth(smoothKeys, false);
    auto const    smoothMid = rawSmooth.createChange(30.0L);
    ASSERT_TRUE(smoothMid.has_value());
    EXPECT_NEAR(smoothMid->position.x, 3.0f, 1e-2f);
    EXPECT_NEAR(smoothMid->distance(), 5.0f, 1e-2f);
    EXPECT_NEAR(smoothMid->yaw, 270.0f, 1e-2f);
    EXPECT_NEAR(smoothMid->pitch, 0.0f, 1e-2f);
    EXPECT_NEAR(std::abs(smoothMid->roll), 180.0f, 1e-2f);

    KeyframeTrack::KeyMap hermiteKeys{
        {0,  makeOrbitKey(CameraInterpolationType::Hermite, {0.0f, 0.0f, 0.0f}, 2.0f, 0.0f,   -20.0f, 170.0f) },
        {20, makeOrbitKey(CameraInterpolationType::Hermite, {2.0f, 2.0f, 0.0f}, 5.0f, 270.0f, 0.0f,   -170.0f)},
        {40, makeOrbitKey(CameraInterpolationType::Hermite, {4.0f, 4.0f, 0.0f}, 8.0f, 540.0f, 20.0f,  170.0f) },
    };
    KeyframeTrack rawHermite(hermiteKeys, false);
    auto const    q1 = rawHermite.createChange(10.0L);
    auto const    q3 = rawHermite.createChange(30.0L);
    ASSERT_TRUE(q1.has_value());
    ASSERT_TRUE(q3.has_value());
    EXPECT_NEAR(q1->yaw, 135.0f, 1e-2f);
    EXPECT_NEAR(q3->yaw, 405.0f, 1e-2f);
    EXPECT_GT(std::abs(q1->roll), 170.0f);

    KeyframeTrack::KeyMap bezierKeys{
        {0,  makeOrbitKey(CameraInterpolationType::CubicBezier, {0.0f, 1.0f, 2.0f}, 3.0f, 0.0f,   -10.0f, 170.0f) },
        {20, makeOrbitKey(CameraInterpolationType::CubicBezier, {4.0f, 5.0f, 6.0f}, 9.0f, 360.0f, 30.0f,  -170.0f)},
    };
    KeyframeTrack rawBezier(bezierKeys, false);
    auto const    bq1  = rawBezier.createChange(5.0L);
    auto const    bmid = rawBezier.createChange(10.0L);
    ASSERT_TRUE(bq1.has_value());
    ASSERT_TRUE(bmid.has_value());
    EXPECT_GT(bq1->yaw, 0.0f);
    EXPECT_LT(bq1->yaw, 180.0f);
    EXPECT_NEAR(bmid->yaw, 180.0f, 1e-2f);
    EXPECT_NEAR(bmid->distance(), 6.0f, 1e-2f);
}

EditorStateExt makeFreeCameraProject() {
    auto  project = makeProject();
    auto& keys    = project.cameras.front().keysByTick;
    keys[10] = makeOrbitKey(CameraInterpolationType::Linear, {1.0f, 2.0f, 3.0f}, 0.0f, 10.0f, -5.0f, 2.0f);
    keys[30] = makeOrbitKey(CameraInterpolationType::Linear, {9.0f, 6.0f, 7.0f}, 0.0f, 70.0f, 15.0f, 8.0f);
    return project;
}

TEST(CameraTimelineEvaluatorTest, PreviewInterpolatesOnlyInsideInclusiveFreeCameraInterval) {
    auto const              project = makeFreeCameraProject();
    CameraTimelineEvaluator preview(project, std::string("camera_1"), false);
    for (int tick : {9, 31}) {
        EXPECT_FALSE(preview.shotAt(tick));
        EXPECT_FALSE(preview.sample({tick, 1}));
        EXPECT_FALSE(preview.sampleCameraById("camera_1", {tick, 1}));
    }
    EXPECT_FALSE(preview.sample({61, 2}));
    EXPECT_FALSE(preview.sampleCameraById("camera_1", {61, 2}));
    for (int tick : {10, 20, 30}) {
        EXPECT_TRUE(preview.shotAt(tick).isEvaluatorDriven());
        auto const pose = preview.sample({tick, 1});
        ASSERT_TRUE(pose);
        EXPECT_NEAR(pose->state.x, 1.0f + (tick - 10) * 0.4f, 1e-4f);
        EXPECT_NEAR(pose->state.yaw, 10.0f + (tick - 10) * 3.0f, 1e-4f);
    }
}

TEST(CameraTimelineEvaluatorTest, FrozenLookAtTargetStaysFixedWhileCameraMoves) {
    using core::replay::ReplaySampleTime;
    auto project = makeFreeCameraProject();
    for (auto& [tick, key] : project.cameras.front().keysByTick) {
        key.position      = {static_cast<float>(tick - 10), 0.0f, 0.0f};
        key.lookAtEnabled = true;
        key.lookAtTarget  = "entity:42";
    }
    auto const anchor = [](ReplaySampleTime const& time, std::string const& subject) {
        EXPECT_EQ(subject, "entity:42");
        return CameraRenderState{static_cast<float>(time.value()), 0.0f, 10.0f};
    };
    int                     tickReads = 0;
    CameraTimelineEvaluator preview(project, std::nullopt, false, {}, {}, anchor, {}, [&] {
        ++tickReads;
        return ReplaySampleTime{39, 2};
    });

    ReplaySampleTime const frozen{19, 2};
    auto const             first = preview.sample({39, 2}, frozen);
    auto const             next  = preview.sample({59, 2}, frozen);
    ASSERT_TRUE(first);
    ASSERT_TRUE(next);
    EXPECT_NEAR(first->state.x, 9.5f, 1e-4f);
    EXPECT_NEAR(next->state.x, 19.5f, 1e-4f);
    EXPECT_NEAR(first->state.yaw, 0.0f, 1e-4f);
    EXPECT_NEAR(next->state.yaw, 45.0f, 1e-4f);
    EXPECT_EQ(tickReads, 0);

    auto const tickPose = preview.sample({59, 2});
    ASSERT_TRUE(tickPose);
    EXPECT_EQ(tickReads, 1);
    EXPECT_NEAR(tickPose->state.yaw, 0.0f, 1e-4f);
    CameraTimelineEvaluator offline(project, std::nullopt, true, {}, {}, anchor);
    auto const              exportPose = offline.sample({59, 2});
    ASSERT_TRUE(exportPose);
    EXPECT_NEAR(exportPose->state.yaw, -45.0f, 1e-4f);
}

TEST(CameraTimelineEvaluatorTest, CustomThirdPersonInterpolatesOffsetsAroundFrozenAnchor) {
    using core::replay::ReplaySampleTime;
    auto project = makeFreeCameraProject();
    for (auto& [tick, key] : project.cameras.front().keysByTick) {
        key.mode                = CameraKeyframeMode::ThirdPerson;
        key.thirdPersonCustom   = true;
        key.thirdPersonDistance = 0.0f;
        key.thirdPersonOffset   = {0.0f, static_cast<float>(tick - 10), 0.0f};
    }
    auto const anchor = [](ReplaySampleTime const& time, std::string const&) {
        return CameraRenderState{static_cast<float>(time.value())};
    };
    CameraTimelineEvaluator preview(project, std::nullopt, false, {}, {}, anchor);
    ReplaySampleTime const  frozen{19, 2};
    auto const              first = preview.sample({15, 1}, frozen);
    auto const              next  = preview.sampleCameraById("camera_1", {25, 1}, frozen);
    ASSERT_TRUE(first);
    ASSERT_TRUE(next);
    EXPECT_NEAR(first->state.x, 9.5f, 1e-4f);
    EXPECT_NEAR(next->state.x, 9.5f, 1e-4f);
    EXPECT_NEAR(first->state.y, 5.0f, 1e-4f);
    EXPECT_NEAR(next->state.y, 15.0f, 1e-4f);
}

TEST(CameraTimelineEvaluatorTest, PreviewNeverLocksToASingleFreeKey) {
    auto project = makeFreeCameraProject();
    project.cameras.front().keysByTick.erase(30);
    CameraTimelineEvaluator preview(project, std::string("camera_1"), false);
    for (int tick : {9, 10, 11}) {
        EXPECT_FALSE(preview.shotAt(tick));
        EXPECT_FALSE(preview.sample({tick, 1}));
        EXPECT_FALSE(preview.sampleCameraById("camera_1", {tick, 1}));
    }
}

TEST(CameraTimelineEvaluatorTest, PreviewKeepsFreeKeysSeparatedByDimensionsOrPersonShots) {
    auto                    project = makeFreeCameraProject();
    CameraTimelineEvaluator split(project, std::nullopt, false, {20});
    for (int tick : {10, 15, 25, 30}) {
        EXPECT_FALSE(split.shotAt(tick));
        EXPECT_FALSE(split.sample({tick, 1}));
    }
    project.cameras.front().keysByTick[20].mode = CameraKeyframeMode::FirstPerson;
    CameraTimelineEvaluator mixed(project);
    EXPECT_FALSE(mixed.shotAt(15));
    ASSERT_TRUE(mixed.shotAt(25));
    EXPECT_EQ(mixed.shotAt(25).mode, CameraKeyframeMode::FirstPerson);
    EXPECT_FALSE(mixed.shotAt(30));
}

TEST(CameraTimelineEvaluatorTest, ExportHoldsEndpointPosesIncludingSingleFreeKeys) {
    auto  project = makeFreeCameraProject();
    auto& keys    = project.cameras.front().keysByTick;
    for (bool single : {false, true}) {
        if (single) keys.erase(30);
        CameraTimelineEvaluator evaluator(project, std::nullopt, true);
        for (int tick : {9, 20, 31}) {
            auto const pose = evaluator.sample({tick, 1});
            ASSERT_TRUE(pose);
            if (!single && tick == 20) {
                EXPECT_NEAR(pose->state.x, 5.0f, 1e-4f);
                EXPECT_NEAR(pose->state.yaw, 40.0f, 1e-4f);
                continue;
            }
            auto const& expected = single || tick < 10 ? keys.at(10) : keys.at(30);
            EXPECT_FLOAT_EQ(pose->state.x, expected.position.x);
            EXPECT_FLOAT_EQ(pose->state.y, expected.position.y);
            EXPECT_FLOAT_EQ(pose->state.z, expected.position.z);
            EXPECT_FLOAT_EQ(pose->state.yaw, expected.yaw);
            EXPECT_FLOAT_EQ(pose->state.pitch, expected.pitch);
            EXPECT_FLOAT_EQ(pose->state.roll, expected.roll);
        }
    }
}

TEST(CameraTimelineEvaluatorTest, FollowModeSuppressesActiveCameraId) {
    EditorStateExt project = makeProject(200);
    CameraKeyframe tpKey;
    tpKey.mode              = CameraKeyframeMode::ThirdPerson;
    tpKey.thirdPersonCustom = true;
    project.cameras[0].keysByTick.emplace(0, tpKey);

    CameraTimelineEvaluator evaluator(project, std::string("camera_1"));
    ASSERT_NE(evaluator.shotAt(0).camera, nullptr);
    EXPECT_EQ(evaluator.shotAt(0).camera->id, "camera_1");
    EXPECT_TRUE(evaluator.shotAt(40).isEvaluatorDriven());

    EXPECT_TRUE(resolveActiveCameraId(true, &evaluator, 0).empty());
    EXPECT_TRUE(resolveActiveCameraId(true, &evaluator, 40).empty());

    EXPECT_EQ(resolveActiveCameraId(false, &evaluator, 0), "camera_1");
    EXPECT_EQ(resolveActiveCameraId(false, &evaluator, 40), "camera_1");
    EXPECT_TRUE(resolveActiveCameraId(false, nullptr, 0).empty());
}

TEST(TimeOfDayEvaluatorTest, EvaluatesInterpolationsAndPrecedence) {
    TimeOfDayTrack track;
    EXPECT_FALSE(evaluateTimeOfDayAt(track, 0.0).has_value());

    track.keysByTick.emplace(20, TimeOfDayKeyframe{1000, CameraInterpolationType::Hold});
    track.enabled = false;
    EXPECT_FALSE(evaluateTimeOfDayAt(track, 20.0).has_value());

    track.enabled = true;
    track.keysByTick.emplace(60, TimeOfDayKeyframe{13000, CameraInterpolationType::Linear});
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 10.0), 1000.0, 1e-3);
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 59.9), 1000.0, 1e-3);
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 60.0), 13000.0, 1e-3);

    track.keysByTick.clear();
    track.keysByTick.emplace(0, TimeOfDayKeyframe{0, CameraInterpolationType::Linear});
    track.keysByTick.emplace(100, TimeOfDayKeyframe{48000, CameraInterpolationType::Linear});
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 25.0), 12000.0, 1e-3);
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 50.0), 24000.0, 1e-3);

    track.keysByTick.clear();
    track.keysByTick.emplace(0, TimeOfDayKeyframe{0, CameraInterpolationType::EaseIn});
    track.keysByTick.emplace(100, TimeOfDayKeyframe{8000, CameraInterpolationType::Linear});
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 50.0), 1000.0, 1e-3);

    track.keysByTick.at(0).interpolationType = CameraInterpolationType::EaseOut;
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 50.0), 7000.0, 1e-3);

    track.keysByTick.at(0).interpolationType = CameraInterpolationType::EaseInOut;
    EXPECT_NEAR(*evaluateTimeOfDayAt(track, 50.0), 4000.0, 1e-3);

    track.keysByTick.clear();
    TimeOfDayKeyframe bezierKey;
    bezierKey.timeOfDay         = 0;
    bezierKey.interpolationType = CameraInterpolationType::CubicBezier;
    bezierKey.bezierCtrl1       = {0.0f, 1.0f};
    bezierKey.bezierCtrl2       = {0.0f, 1.0f};
    track.keysByTick.emplace(0, bezierKey);
    track.keysByTick.emplace(100, TimeOfDayKeyframe{10000, CameraInterpolationType::Linear});
    EXPECT_GT(*evaluateTimeOfDayAt(track, 50.0), 5000.0);

    // Precedence: Active track > daytimeOverrideEnabled > nullopt.
    EditorStateExt project = makeProject(200);
    EXPECT_FALSE(resolveEffectiveTimeOfDay(project, 50.0).has_value());

    project.daytimeOverrideEnabled = true;
    project.daytimeOverrideTicks   = 18000;
    EXPECT_NEAR(*resolveEffectiveTimeOfDay(project, 50.0), 18000.0, 1e-3);

    project.timeOfDayTrack.enabled = false;
    project.timeOfDayTrack.keysByTick.emplace(0, TimeOfDayKeyframe{1000, CameraInterpolationType::Linear});
    EXPECT_FALSE(hasActiveTimeOfDayTrack(project));
    EXPECT_NEAR(*resolveEffectiveTimeOfDay(project, 50.0), 18000.0, 1e-3);

    project.timeOfDayTrack.enabled = true;
    project.timeOfDayTrack.keysByTick.emplace(100, TimeOfDayKeyframe{13000, CameraInterpolationType::Linear});
    EXPECT_TRUE(hasActiveTimeOfDayTrack(project));
    EXPECT_NEAR(*resolveEffectiveTimeOfDay(project, 50.0), 7000.0, 1e-3);
}

TEST(WeatherEvaluatorTest, EvaluatesDiscreteKeysAndOverridePrecedence) {
    WeatherTrack track;
    EXPECT_FALSE(hasActiveWeatherTrack(track));
    EXPECT_FALSE(evaluateWeatherAt(track, 0.0).has_value());

    track.keysByTick.emplace(20, WeatherKeyframe{WeatherOverride::Rain});
    track.keysByTick.emplace(60, WeatherKeyframe{WeatherOverride::Thunder});
    track.keysByTick.emplace(100, WeatherKeyframe{WeatherOverride::Recorded});

    track.enabled = false;
    EXPECT_FALSE(hasActiveWeatherTrack(track));
    EXPECT_FALSE(evaluateWeatherAt(track, 60.0).has_value());

    track.enabled = true;
    EXPECT_TRUE(hasActiveWeatherTrack(track));
    EXPECT_FALSE(evaluateWeatherAt(track, 19.99).has_value());
    EXPECT_FALSE(evaluateWeatherAt(track, std::numeric_limits<double>::quiet_NaN()).has_value());
    EXPECT_FALSE(evaluateWeatherAt(track, std::numeric_limits<double>::infinity()).has_value());
    EXPECT_EQ(evaluateWeatherAt(track, 20.0), WeatherOverride::Rain);
    EXPECT_EQ(evaluateWeatherAt(track, 59.99), WeatherOverride::Rain);
    EXPECT_EQ(evaluateWeatherAt(track, 60.0), WeatherOverride::Thunder);
    EXPECT_EQ(evaluateWeatherAt(track, 100.0), WeatherOverride::Recorded);

    EditorStateExt project  = makeProject(200);
    project.weatherOverride = WeatherOverride::Overcast;
    project.weatherTrack    = track;
    EXPECT_EQ(resolveEffectiveWeather(project, 10.0), WeatherOverride::Overcast);
    EXPECT_EQ(resolveEffectiveWeather(project, 20.0), WeatherOverride::Rain);
    EXPECT_EQ(resolveEffectiveWeather(project, 100.0), WeatherOverride::Recorded);

    project.weatherTrack.enabled = false;
    EXPECT_EQ(resolveEffectiveWeather(project, 60.0), WeatherOverride::Overcast);
}

TEST(SpeedEvaluatorTest, SamplesSpeedCurvesAppliesTimelapsePrecedenceAndMapsTime) {
    SpeedTrack track;
    EXPECT_DOUBLE_EQ(sampleSpeedTrackAt(track, 10.0L), 1.0);

    track.keysByTick.emplace(20, SpeedKeyframe{2.0f, CameraInterpolationType::Linear});
    track.keysByTick.emplace(60, SpeedKeyframe{6.0f, CameraInterpolationType::Linear});

    track.enabled = false;
    EXPECT_DOUBLE_EQ(sampleSpeedTrackAt(track, 40.0L), 1.0);

    track.enabled = true;
    EXPECT_NEAR(sampleSpeedTrackAt(track, 0.0L), 2.0, 1e-4);
    EXPECT_NEAR(sampleSpeedTrackAt(track, 40.0L), 4.0, 1e-4);
    EXPECT_NEAR(sampleSpeedTrackAt(track, 90.0L), 6.0, 1e-4);

    // Hold keeps left speed until right tick.
    track.keysByTick.at(20).interpolationType = CameraInterpolationType::Hold;
    EXPECT_NEAR(sampleSpeedTrackAt(track, 59.5L), 2.0, 1e-4);
    EXPECT_NEAR(sampleSpeedTrackAt(track, 60.0L), 6.0, 1e-4);

    // Smooth curve & clamping to MaxSpeedKeyframeValue.
    track.keysByTick.clear();
    track.keysByTick.emplace(0, SpeedKeyframe{1.0f, CameraInterpolationType::Smooth});
    track.keysByTick.emplace(20, SpeedKeyframe{50.0f, CameraInterpolationType::Smooth});
    EXPECT_NEAR(sampleSpeedTrackAt(track, 20.0L), static_cast<double>(MaxSpeedKeyframeValue), 1e-4);

    // effectiveSpeedAt prefers active TimelapseTrack over SpeedTrack.
    EditorStateExt project     = makeProject(100);
    project.speedTrack.present = true;
    project.speedTrack.keysByTick.emplace(0, SpeedKeyframe{2.0f, CameraInterpolationType::Hold});
    EXPECT_TRUE(hasActiveSpeedCurve(project));
    EXPECT_NEAR(effectiveSpeedAt(project, 25.0L), 2.0, 1e-4);

    project.timelapseTrack.present = true;
    project.timelapseTrack.keysByTick.emplace(10, TimelapseKeyframe{0});
    project.timelapseTrack.keysByTick.emplace(90, TimelapseKeyframe{20}); // 80 replay ticks / 20 out = 4.0x
    EXPECT_NEAR(effectiveSpeedAt(project, 25.0L), 4.0, 1e-4);

    // SpeedTimeMapping at constant 2x speed: 100 replay ticks = 50 unscaled ticks = 2.5 output seconds.
    project.timelapseTrack = {};
    SpeedTimeMapping mapping(project, 100);
    EXPECT_EQ(mapping.totalTicks(), 100);
    EXPECT_NEAR(mapping.unscaledTicksAt(100.0L), 50.0, 1e-4);
    EXPECT_NEAR(mapping.replayTickForUnscaled(25.0L), 50.0, 1e-4);
    EXPECT_NEAR(mapping.outputSecondsBetween(0, 100), 2.5, 1e-4);
    EXPECT_NEAR(mapping.totalOutputSecondsForEnabledSlices(project), 2.5, 1e-4);
}

TEST(FreezeEvaluatorTest, EvaluatesInstantDelayedContiguousAndUnfrozenSpans) {
    FreezeTrack track;
    EXPECT_FALSE(hasActiveFreezeTrack(track));
    EXPECT_DOUBLE_EQ(computeFreezePowerBase(0), 0.0);
    EXPECT_GT(computeFreezePowerBase(5), 0.0);
    EXPECT_LT(computeFreezePowerBase(5), 1.0);

    // Disabled / empty / before-first -> unfrozen passthrough.
    track.keysByTick.emplace(20, FreezeKeyframe{true, 0});
    track.enabled = false;
    auto eval     = evaluateFreezeAt(track, 30.0L);
    EXPECT_FALSE(eval.frozen);
    EXPECT_FALSE(eval.worldFrozen);
    EXPECT_NEAR(static_cast<double>(eval.clientTick), 30.0, 1e-6);

    track.enabled = true;
    EXPECT_TRUE(hasActiveFreezeTrack(track));
    EXPECT_FALSE(evaluateFreezeAt(track, 19.5L).frozen);
    EXPECT_FALSE(evaluateFreezeAt(track, std::numeric_limits<long double>::quiet_NaN()).frozen);

    // Instant freeze (delay == 0) + contiguous frozen keyframe keeps original anchor.
    track.keysByTick.emplace(40, FreezeKeyframe{true, 5});
    track.keysByTick.emplace(80, FreezeKeyframe{false, 0});
    eval = evaluateFreezeAt(track, 55.0L);
    EXPECT_TRUE(eval.frozen);
    EXPECT_TRUE(eval.worldFrozen);
    EXPECT_EQ(eval.anchorTick, 20);
    EXPECT_NEAR(static_cast<double>(eval.clientTick), 20.0, 1e-6);

    // Delayed freeze eases clientTick until elapsed >= frozenDelay.
    FreezeTrack delayedTrack;
    delayedTrack.keysByTick.emplace(10, FreezeKeyframe{true, 5});
    delayedTrack.keysByTick.emplace(50, FreezeKeyframe{false, 0});
    auto const midDelay = evaluateFreezeAt(delayedTrack, 12.5L);
    EXPECT_TRUE(midDelay.frozen);
    EXPECT_FALSE(midDelay.worldFrozen);
    EXPECT_EQ(midDelay.frozenDelay, 5);
    EXPECT_GT(midDelay.clientTick, 10.0L);
    EXPECT_LT(midDelay.clientTick, 10.999L);

    auto const settled = evaluateFreezeAt(delayedTrack, 15.0L);
    EXPECT_TRUE(settled.frozen);
    EXPECT_TRUE(settled.worldFrozen);
    EXPECT_NEAR(static_cast<double>(settled.clientTick), 10.999, 1e-4);

    EXPECT_FALSE(evaluateFreezeAt(delayedTrack, 50.0L).frozen);

    auto const spans = collectFreezeSpans(delayedTrack, 40);
    ASSERT_EQ(spans.size(), 1u);
    EXPECT_EQ(spans[0].startTick, 10);
    EXPECT_EQ(spans[0].endTick, 40);
    EXPECT_EQ(spans[0].frozenDelay, 5);
}

TEST(TimelapseEvaluatorTest, RoundsExactDecimalDurationsHalfUpAtTwentyTicksPerSecond) {
    EXPECT_EQ(parseTimelapseDurationTicks("1.225"), 25);
    EXPECT_EQ(parseTimelapseDurationTicks("0.025"), 1);
    EXPECT_EQ(parseTimelapseDurationTicks("0.075"), 2);
    EXPECT_EQ(parseTimelapseDurationTicks("1.275"), 26);
    EXPECT_EQ(parseTimelapseDurationTicks("0.0249"), 0);
    EXPECT_EQ(parseTimelapseDurationTicks("\t3 \r\n"), 60);
    EXPECT_EQ(parseTimelapseDurationTicks("1.25"), 25);
    EXPECT_EQ(parseTimelapseDurationTicks("0:59.999"), 1200);
    EXPECT_EQ(parseTimelapseDurationTicks("0.0004m 0.001s"), 1);
    EXPECT_EQ(parseTimelapseDurationTicks("0.0249999999999999999999999"), 0);
    EXPECT_EQ(parseTimelapseDurationTicks("9999999999999999999999999"), state::editing::model::MaxTimelapseOutputTicks);
    EXPECT_FALSE(parseTimelapseDurationTicks("9999999999999999999999999.1.2").has_value());
}

TEST(TimelapseEvaluatorTest, EvaluatesSegmentsSuggestsOutputsAndParsesDurations) {
    TimelapseTrack track;
    track.keysByTick.emplace(20, TimelapseKeyframe{10});
    track.keysByTick.emplace(120, TimelapseKeyframe{30}); // deltaTick=100, deltaOut=20 -> 5.0x
    track.keysByTick.emplace(160, TimelapseKeyframe{30}); // deltaOut=0 -> invalid segment

    auto const segments = collectTimelapseSegments(track);
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_TRUE(segments[0].valid);
    EXPECT_NEAR(segments[0].speed, 5.0, 1e-5);
    EXPECT_FALSE(segments[1].valid);

    EXPECT_TRUE(hasValidTimelapseSegment(track));
    EXPECT_TRUE(hasActiveTimelapseTrack(track));

    auto const eval = evaluateTimelapseAt(track, 50.0L);
    EXPECT_TRUE(eval.active);
    EXPECT_NEAR(eval.speed, 5.0, 1e-5);
    EXPECT_EQ(eval.segmentStartTick, 20);
    EXPECT_EQ(eval.segmentEndTick, 120);
    EXPECT_EQ(eval.outputDeltaTicks, 20);

    EXPECT_FALSE(evaluateTimelapseAt(track, 10.0L).active);
    EXPECT_FALSE(evaluateTimelapseAt(track, 130.0L).active);

    track.enabled = false;
    EXPECT_FALSE(hasActiveTimelapseTrack(track));
    EXPECT_FALSE(sampleTimelapseSpeedAt(track, 50.0L).has_value());
    track.enabled = true;

    // suggestTimelapseOutputTicks
    EXPECT_EQ(suggestTimelapseOutputTicks(TimelapseTrack{}, 50), 0);
    EXPECT_EQ(suggestTimelapseOutputTicks(track, 20), 10);
    EXPECT_EQ(suggestTimelapseOutputTicks(track, 70), 20);
    EXPECT_GT(suggestTimelapseOutputTicks(track, 200), 30);

    // parseTimelapseDurationTicks
    EXPECT_EQ(parseTimelapseDurationTicks("100t"), 100);
    EXPECT_EQ(parseTimelapseDurationTicks("25T"), 25);
    EXPECT_EQ(parseTimelapseDurationTicks("1:30"), 1800);
    EXPECT_EQ(parseTimelapseDurationTicks("1:02:03"), 74460);
    EXPECT_EQ(parseTimelapseDurationTicks("2m 30s"), 3000);
    EXPECT_EQ(parseTimelapseDurationTicks("4.5"), 90);
    EXPECT_FALSE(parseTimelapseDurationTicks("").has_value());
    EXPECT_FALSE(parseTimelapseDurationTicks("1:75").has_value());
    EXPECT_FALSE(parseTimelapseDurationTicks("abc").has_value());
}

} // namespace
} // namespace playback::keyframe
